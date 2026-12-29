/*
 * DtvMetalDevice.m — DarwinTV full Metal device bundle for tvOS 16.6 (ADR 0013, step 2).
 *
 * Ported and adapted from oosexgang/hakios-xnu-kernel:
 *   - components/metal/src/metal_driver.m
 *
 * Copyright (c) 2026 HakiOS contributors; modifications (c) 2026 DarwinTV contributors
 * SPDX-License-Identifier: APSL-2.0
 */

/*


 * The device object of a Metal driver for this port, as a real library.
 *
 * What Metal demands of a plugin's device class was measured rather than guessed
 * (docs/metal.md section 10): `MTLAddDevice` (0x181a1875c) wants an object that comes back
 * non-nil from -initWithAcceleratorPort:, conforms to MTLDevice and MTLDeviceSPI -- both
 * asserted, both fatal -- and answers -featureProfile, -maxBufferLength and
 * -supportsVertexAmplificationCount:. Four methods. Everything else in the registration
 * path, including the 64-field limits table and the 42 feature queries, _MTLDevice fills
 * in itself once -featureProfile answers.
 *
 * Three decisions in how this is written, each for a measured reason:
 *
 *   - The class is declared in SOURCE, not built with objc_allocateClassPair as the probes
 *     did. That needs the private class symbol at link time, and it is bindable: IOGPU
 *     itself imports `_OBJC_CLASS_$__MTLDevice` together with its metaclass. Only the name
 *     is declared here -- nothing about Apple's 36 ivars or their offsets, which belong to
 *     Metal 306.6.4 and are nowhere written down. Our own ivars are placed by the runtime
 *     after Apple's, which is what the non-fragile ABI is for.
 *   - `<MTLDeviceSPI>` is declared at RUNTIME, with class_addProtocol. The protocol is
 *     private and requires 337 instance methods; writing that declaration out would mean
 *     copying 337 signatures we do not implement, and the only thing the two assertions in
 *     MTLAddDevice read is conformsToProtocol:. One call says the same thing truthfully.
 *     MTLDeviceSPI adopts MTLDevice, so one declaration satisfies both.
 *   - -initWithAcceleratorPort: opens this port's OWN gpu service, `HakiosGPU`, the way
 *     Mesa's shim does (tools/mesa/darwin-drm/darwin_drm.c: IOServiceOpen with type 0,
 *     then msm-shaped requests through IOConnectCallStructMethod). That is the road the
 *     resource layer will take, and it already carries Mesa's own dispatches today. The
 *     IOGPU road was measured shut: IOServiceOpen on our IOAcceleratorES service with
 *     Apple's type 1 answers kIOReturnUnsupported.
 *
 * The first resource is here too. A Metal buffer on this port is a GEM allocation of the
 * kernel's own gpu driver, made and mapped exactly the way Mesa's shim makes and maps one
 * (tools/mesa/darwin-drm/darwin_drm.c): kMsmGemNew (0x42) for the memory, MSM_INFO_GET_IOVA
 * through kMsmGemInfo (0x43) for the address the GPU sees, IOConnectMapMemory64 for the
 * address the processor sees, kDrmGemClose (0x09) to give it back. The kernel makes that
 * memory write-combined, with no cache of this processor between the program and what the
 * GPU reads, which is also why -didModifyRange: has nothing to do.
 *
 * Metal.framework has no `_MTLBuffer` to inherit -- only `_MTLResource`, a thin base over
 * `_MTLObjectWithLabel` -- so the buffer class is ours, as it is in Apple's own drivers
 * (`IOGPUMetalBuffer`, `AGXA11FamilyBuffer`).
 *
 * The compute path is here too, and it is where subsystem (1) finally carries something.
 * Metal hands a driver one function's LLVM module through -[_MTLFunction bitcodeData], and
 * those bytes were checked against our own AIR reader over all eleven functions of
 * AV1SW.metallib -- same lengths, same checksums (docs/metal.md 10.12). The front end that
 * reads them lives in Mesa, so the compiling and the dispatching are asked of
 * libdtv-air.dylib (air_library.h says where) through the contract in tools/mesa/air/air_metal.h.
 *
 * That library is loaded with dlopen rather than linked, for a measured reason: the device
 * object must exist even when there is no GPU. The port starts the Adreno only with the
 * boot argument gpu=1, and a device that refuses to be created at all would take Metal's
 * whole discovery down with it; a device that answers its name and its limits and refuses
 * to make a pipeline is the truthful object in that case.
 *
 * Ordering is Metal's, not Gallium's: an encoder RECORDS its dispatches and the command
 * buffer runs them when it is committed. Dispatching as they are encoded would be less
 * code and would quietly reorder work an application committed in a particular order.
 *
 * Depth and stencil are here, and what that amounts to is four things: a texture of a depth
 * pixel format, an MTLDepthStencilState over the private _MTLDepthStencilState (whose SPI
 * has four methods Apple leaves answering NO, overridden here with the truth about the
 * descriptor), the render pass descriptor's depth and stencil attachments, and the
 * depth-range half of -setViewport:, which is the only thing in Metal that moves this
 * driver's quad in z at all.
 *
 * ARGUMENT BUFFERS are here, and what they are here is a RECORDER: Metal's encoder writes
 * 8-byte handles into a buffer and those are an Apple GPU's descriptors, so this driver
 * records (resource, Metal id) against (destination buffer, destination offset) instead
 * and the draw binds every member the pipeline's shaders declare. The buffer's contents
 * are never read, and an argument buffer the application did not fill through an encoder
 * is refused BY NAME (docs/air.md 8.2, and the MTLArgumentEncoder implementation at the
 * end of this file).
 *
 * BUFFER OFFSETS are honoured, which they were not: Metal's own `offset:` is recorded at
 * the encoder and judged at the draw, where the pipeline says whether an index is a
 * stream, a set or a buffer argument. A `constant` one is served at any offset -- the
 * compiler library uploads the block when the GPU cannot fetch from that offset -- and a
 * `device` one the GPU cannot fetch from is refused by name, because the shader may write
 * it and a copy would lose the writes.
 *
 * HEAPS are here, as ACCOUNTING rather than suballocation. A heap of this driver
 * (DtvMetalHeap, below) is an object over the descriptor's size: -newBufferWithLength:options:
 * and -newTextureWithDescriptor: on it make an ORDINARY buffer or texture of this device --
 * its own Mesa allocation, exactly as the device's own entry points make -- and account the
 * size against the heap's. An allocation that does not fit what is left is refused (nil, as
 * Metal does) and the space comes back when the resource is released; the offsets are
 * bookkeeping in that accounting space (heap_account.h, pure C and checked on the
 * host), not addresses in a shared mapping: -makeAliasable gives a resource's space back to
 * the accounting, as Metal does, and the next resource there has memory of its own, so nothing
 * ever aliases. Placement heaps are refused by name, as other refusals are.
 *
 * What is NOT here, and is not pretended: blit encoders, events, multisample
 * resolve, and the rectangle half of a viewport -- the rest of docs/metal.md 10.8.
 *
 * Every line this file writes carries the PROCESS it was written by
 * (`hakiosmetal[progname pid]:`, see rw_print): a driver is a library, four or five
 * Metal clients are alive in one boot of this port, and a refusal nobody can attribute
 * is half a refusal.
 */

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import "glcoreir.h"   /* GLCoreIR -> AIR, for OpenGL-over-Metal's functions (dtvgl=1) */
#import "gldrawable.h" /* what an OpenGL context attached to a window draws into (dtvgl=1) */
#import "DtvMetalReflection.h" /* what a pipeline's functions take, for SceneKit */
#include <mach/mach_time.h>
#include <pthread.h>              /* rw_thread_say: which thread held the context, which waited (Q183) */
#include <stdio.h>
#include <unistd.h>
#include <TargetConditionals.h>   /* TARGET_OS_OSX: the macOS build's -featureProfile default */

/* A pipeline that took long to make, said with its function and the time: a process that
 * makes several at launch can miss its check-in (glass19: MercuryPoster's extension,
 * XPC_EXIT_REASON_EXTENSION_CHECK_IN_TIMEOUT, its wallpaper never shown). */
static void rw_print(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
@class DtvMetalWork;
static void rw_say_sync_inputs(DtvMetalWork *work);
static void rw_blend_text(char *out, size_t size, MTLRenderPipelineDescriptor *descriptor);
static void rw_say_surface_colour(IOSurfaceRef surface, const uint8_t *base, size_t row, size_t width,
				  size_t height, bool in);
/* dtvmetal_dtrace: the number a texture prints as, given by -[DtvMetalTexture dtvTraceId] the
 * first time a trace names it, and the whole of that trace is below the compute trace's own
 * helpers (a texture's methods are declared long before either). */
static unsigned rw_dtrace_texture_number(void);

static void
rw_say_slow(const char *what, const char *name, uint64_t t0)
{
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	uint64_t ms = (mach_absolute_time() - t0) * tb.numer / tb.denom / 1000000ull;
	if (ms >= 50) {
		rw_print("%s %s took %llu ms\n", what, name ? name : "?", (unsigned long long)ms);
	}
}
/* A command buffer that took long to run, said with what was in it: under QEMU, where the
 * shaders run on the processor, how long a frame of the window server's takes and whether it
 * waited for another thread's work first. The first 40 of a process, then one in 50. */
/* the command buffers run so far: what a no-copy buffer looks at its caller's pages again once per */
static unsigned rw_commit_epoch;
/* ... and the one this thread is running, 0 when it runs none (follow.h) */
static __thread unsigned rw_this_run;
/* dtvmetal_async: YES while this thread runs a command buffer's work after its -commit returned, or ends it
 * (rw_waiter_queue); and how many
 * committed buffers have not finished their run (-[MTLResource isComplete] answers from it) */
static __thread BOOL rw_on_submission_thread;
static unsigned rw_runs_in_flight;
static dispatch_queue_t rw_submit_queue(void);
static dispatch_queue_t rw_waiter_queue(void);

/* Whether every committed buffer has run; and waiting for that. Without dtvmetal_async a commit is its run. */
static BOOL
rw_runs_done(void)
{
	return __atomic_load_n(&rw_runs_in_flight, __ATOMIC_ACQUIRE) == 0;
}

static void
rw_runs_wait(void)
{
	/* the queues are serial: what was committed before has run when the first block does, and has
	 * been handed to the second queue, if it ends there (dtvmetal_fence) */
	if (!rw_runs_done() && !rw_on_submission_thread) {
		dispatch_sync(rw_submit_queue(), ^{ });
		dispatch_sync(rw_waiter_queue(), ^{ });
	}
}

/*
 * The calling thread as the unified log writes it -- its kernel thread ID in hex, the number after the
 * colon of `WindowServer[102:33d]` -- with its name when it has one. Q183: in m27-mu-46 the window server's
 * `Timer delayed by N s` lines (thread 33d) matched every slow command buffer to the second, which says
 * the commit runs on that thread; the next boot says it here instead of by inference.
 */
static const char *
rw_thread_say(char *buf, size_t size)
{
	char name[64] = "";
	uint64_t tid = 0;

	(void)pthread_threadid_np(NULL, &tid);
	(void)pthread_getname_np(pthread_self(), name, sizeof(name));
	snprintf(buf, size, "thread %llx%s%s", (unsigned long long)tid, name[0] != '\0' ? " " : "", name);
	return buf;
}

/* t_commit and committer: when -commit handed the buffer to the submission thread, and the kernel
 * thread ID that committed it (dtvmetal_async); 0 for a buffer run in -commit itself. */
static void
rw_say_slow_buffer(unsigned draws, unsigned dispatches, unsigned blits, uint64_t t_wait,
                   uint64_t t0, uint64_t t_commit, uint64_t committer)
{
	static unsigned said;
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	uint64_t now = mach_absolute_time();
	uint64_t ms = (now - t0) * tb.numer / tb.denom / 1000000ull;
	uint64_t waited = (t0 - t_wait) * tb.numer / tb.denom / 1000000ull;
	uint64_t queued = t_commit != 0 ? (t_wait - t_commit) * tb.numer / tb.denom / 1000000ull : 0;
	if (ms < 1000 && waited < 1000 && queued < 1000) {
		return;
	}
	unsigned n = said++;
	if (n < 40 || n % 50 == 0) {
		char who[96];
		char async[96] = "";

		if (t_commit != 0) {
			snprintf(async, sizeof(async), ", %llu ms after thread %llx committed it",
			         (unsigned long long)queued, (unsigned long long)committer);
		}
		rw_print("a command buffer of %u draws, %u dispatches and %u blits took %llu ms, after "
		         "waiting %llu ms for the context (%s%s)\n", draws, dispatches, blits,
		         (unsigned long long)ms, (unsigned long long)waited, rw_thread_say(who, sizeof(who)),
		         async);
	}
}
#import <Metal/Metal.h>          /* for MTLSize and the public enumerations, nothing private */
#include <fcntl.h>
#include <unistd.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <pthread.h>

/*
 * The compiler library's one Gallium context, which is not thread-safe: the window server writes textures
 * (-replaceRegion:) and reads them from other threads than the one that commits, and two threads in the context at
 * once corrupt its state -- textures with other textures' texels in them, blocks of colour. Every call that reaches the
 * context holds this (recursive: a commit refreshes textures from surfaces through -replaceRegion:).
 * A command buffer holds it for its whole run, in -commit or, with dtvmetal_async, on the submission thread
 * (rw_async_mode): Q183 measured that run as the holder of this lock, never its waiter.
 */
static pthread_mutex_t rw_pipe_lock;
static pthread_once_t rw_pipe_once = PTHREAD_ONCE_INIT;

static void
rw_pipe_init(void)
{
	pthread_mutexattr_t attr;

	pthread_mutexattr_init(&attr);
	pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(&rw_pipe_lock, &attr);
	pthread_mutexattr_destroy(&attr);
}

static void
rw_pipe_enter(void)
{
	pthread_once(&rw_pipe_once, rw_pipe_init);
	pthread_mutex_lock(&rw_pipe_lock);
}

static void
rw_pipe_leave(void)
{
	pthread_mutex_unlock(&rw_pipe_lock);
}

/* the keys of a specialised function's associated objects (rw_specialize, at the end of this file) */
static char rw_key_base, rw_key_values, rw_key_air;
/* CoreAnimation's generic uber shader and what is done with it (at the end of this file) */
static int rw_generic_mode(void);
static bool rw_is_generic(id base, id values);
static bool rw_reads_framebuffer(id base, id values);

/* every call into the compiler library, under rw_pipe_lock (the making of a pipeline takes it itself, or needs none) */
#define MESA(fn, ...) ({ rw_pipe_enter(); __typeof__(mesa.fn(__VA_ARGS__)) rw_r_ = mesa.fn(__VA_ARGS__); rw_pipe_leave(); rw_r_; })
#define MESA_VOID(fn, ...) do { rw_pipe_enter(); mesa.fn(__VA_ARGS__); rw_pipe_leave(); } while (0)
#include <os/lock.h>
#include <os/log.h>              /* where the lines go when Apple's Sandbox refuses the console */
#include <mach/mach.h>
#include <dlfcn.h>
#include <ptrauth.h>             /* a return address without its signature, for dladdr */
#include <errno.h>               /* strerror, for a trace file that cannot be written */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>            /* mkdir, for dtvmetal_ctrace_dump=1's directory */
#include <sys/sysctl.h>
#include <unistd.h>

#if defined(__has_include) && __has_include(<IOKit/IOKitLib.h>)
#include <IOKit/IOKitLib.h>
#else
/*
 * AppleTVOS SDK omits IOKit.framework headers even though IOKit.framework is
 * present in the tvOS dyld shared cache. Declare the exact C ABI prototypes.
 */
typedef mach_port_t io_object_t;
typedef io_object_t io_registry_entry_t;
typedef io_object_t io_service_t;

#define IO_OBJECT_NULL ((io_object_t)0)
#ifndef kIOReturnSuccess
#define kIOReturnSuccess ((kern_return_t)0)
#endif

extern kern_return_t IOObjectRetain(io_object_t object);
extern kern_return_t IOObjectRelease(io_object_t object);
extern kern_return_t IORegistryEntryGetRegistryEntryID(io_registry_entry_t entry,
						       uint64_t *entryID);
#endif

#include "air_library.h"            /* where libdtv-air.dylib is: in the bundle, else its old place */
#include "air_metal.h"
#include "boot_args.h"              /* the boot line, or what stands for it where a sandbox hides it */
#include "answers.h"                /* which image hears yes to which family (dtvmetal_auto=N), pure C */
#include "ctrace.h"                 /* what a traced dispatch's texels hold (dtvmetal_ctrace=N) */
#include "drawable.h"
#include "follow.h"                 /* when a texture over a buffer looks at it again, pure C */
#include "gpu_memory.h"             /* the memory the GPU may hold, for the two size answers, pure C */
#include "import.h"                 /* the import decisions of dtvgpu_import=1, pure C */
#include "rw_depth_air.h"           /* rw_depth.metal: the fragment shader of a pipeline that draws depth alone */
#include "rw_null_air.h"            /* rw_null.metal: the generic uber shader's stand-in (rw_generic_mode) */
#include "pages.h"                  /* whether a program's pages changed: their check sum, pure C */
#include "stats.h"                  /* the per-second counters of dtvmetal_stats=N, pure C */
#include "heap_account.h"     /* a heap's accounting of its size: the free ranges, pure C */
#include "stitchable.h"    /* the [[stitchable]] reflection of dtvmetal_ci= (end of file) */
#include "ycbcr_target.h"  /* both planes of a Y'CbCr surface as one render target (dtvmetal_ycbcr=1) */

/*
 * ctrace.h decodes a texel by MTLPixelFormat's NUMBER, because it has no Metal headers to read
 * the names from, and it goes to a guest where a wrong width reads the wrong texels and says
 * so in a trace line nobody can check. So the numbers are checked against Apple's here, where
 * the SDK is in hand, exactly as MTLVertexFormat's table is below.
 */
_Static_assert((int)MTLPixelFormatR8Unorm == 10 && (int)MTLPixelFormatR16Float == 25 &&
		   (int)MTLPixelFormatR32Float == 55 && (int)MTLPixelFormatR16Uint == 23 &&
		   (int)MTLPixelFormatR32Uint == 53 && (int)MTLPixelFormatRG8Unorm == 30 &&
		   (int)MTLPixelFormatRG16Float == 65 && (int)MTLPixelFormatRG32Float == 105 &&
		   (int)MTLPixelFormatRG32Uint == 103 && (int)MTLPixelFormatRGBA8Unorm == 70 &&
		   (int)MTLPixelFormatRGBA8Unorm_sRGB == 71 &&
		   (int)MTLPixelFormatBGRA8Unorm == 80 &&
		   (int)MTLPixelFormatBGRA8Unorm_sRGB == 81 &&
		   (int)MTLPixelFormatRGB10A2Unorm == 90 &&
		   (int)MTLPixelFormatBGR10A2Unorm == 94 &&
		   (int)MTLPixelFormatR16Unorm == 20 && (int)MTLPixelFormatRG16Unorm == 60 &&
		   (int)MTLPixelFormatRGBA16Unorm == 110 &&
		   (int)MTLPixelFormatRGBA16Float == 115 &&
		   (int)MTLPixelFormatRGBA16Uint == 113 &&
		   (int)MTLPixelFormatRGBA32Float == 125 &&
		   (int)MTLPixelFormatRGBA32Uint == 123,
	       "MTLPixelFormat's numbers are not where ctrace.h's decoder has them: a trace of a "
	       "compute dispatch or a draw would read the wrong texels");

/*
 * The library's MTLVertexFormat table, checked against Apple's own header HERE, where the
 * SDK is in hand: tools/mesa/air/air_metal.c carries those numbers as literals (it has no
 * Metal headers to read them from), this file is compiled against
 * iPhoneOS16.5.sdk/System/Library/Frameworks/Metal.framework/Headers/MTLVertexDescriptor.h,
 * and a disagreement between the two would be a vertex fetched in the wrong format rather
 * than anything that fails. So it is a build failure of this driver instead.
 *
 * Nothing in this file switches on these names; they are asserted and otherwise the
 * numbers pass through as the application gave them, exactly as MTLPixelFormat does.
 */
_Static_assert((int)MTLVertexFormatInvalid == 0 && (int)MTLVertexFormatUChar2 == 1 &&
		   (int)MTLVertexFormatChar2 == 4 &&
		   (int)MTLVertexFormatUChar2Normalized == 7 &&
		   (int)MTLVertexFormatChar2Normalized == 10,
	       "MTLVertexFormat's 8-bit forms are not where air_metal.c's table has them");
_Static_assert((int)MTLVertexFormatUShort2 == 13 && (int)MTLVertexFormatShort2 == 16 &&
		   (int)MTLVertexFormatUShort2Normalized == 19 &&
		   (int)MTLVertexFormatShort2Normalized == 22 &&
		   (int)MTLVertexFormatHalf2 == 25,
	       "MTLVertexFormat's 16-bit forms are not where air_metal.c's table has them");
_Static_assert((int)MTLVertexFormatFloat == 28 && (int)MTLVertexFormatFloat4 == 31 &&
		   (int)MTLVertexFormatInt == 32 && (int)MTLVertexFormatUInt == 36 &&
		   (int)MTLVertexFormatInt1010102Normalized == 40 &&
		   (int)MTLVertexFormatUInt1010102Normalized == 41 &&
		   (int)MTLVertexFormatUChar4Normalized_BGRA == 42,
	       "MTLVertexFormat's 32-bit forms are not where air_metal.c's table has them");
_Static_assert((int)MTLVertexFormatUChar == 45 && (int)MTLVertexFormatChar == 46 &&
		   (int)MTLVertexFormatUCharNormalized == 47 &&
		   (int)MTLVertexFormatCharNormalized == 48 &&
		   (int)MTLVertexFormatUShort == 49 && (int)MTLVertexFormatShort == 50 &&
		   (int)MTLVertexFormatUShortNormalized == 51 &&
		   (int)MTLVertexFormatShortNormalized == 52 &&
		   (int)MTLVertexFormatHalf == 53,
	       "MTLVertexFormat's one-component forms are not where air_metal.c's table "
	       "has them");
_Static_assert((int)MTLVertexStepFunctionConstant == 0 &&
		   (int)MTLVertexStepFunctionPerVertex == 1 &&
		   (int)MTLVertexStepFunctionPerInstance == 2 &&
		   (int)MTLVertexStepFunctionPerPatch == 3 &&
		   (int)MTLVertexStepFunctionPerPatchControlPoint == 4,
	       "MTLVertexStepFunction is not what air_metal.c's refusals name");

/*
 * THE BLEND ENUMERATIONS, asserted for the same reason and with more riding on it: the
 * compiler library maps all three BY TABLE, and if Apple's numbering were not what those
 * tables assume the result would be a composite with the wrong arithmetic in it rather
 * than anything that fails. MTLBlendFactor and pipe_blendfactor agree on only two of
 * nineteen values, so there is no cast to fall back on and no accident that would be
 * harmless.
 *
 * This is one of the two independent sources for the numbering, and it is the one that
 * can be made into a BUILD FAILURE: the SDK header compiled against here is
 * iPhoneOS16.5.sdk's own MTLRenderPipeline.h, the release this driver runs on.
 *
 * MTLColorWriteMask is the one to look at twice. Its bits run from Alpha at 1 << 0 up to
 * Red at 1 << 3, which is the OPPOSITE ORDER from Gallium's colormask, where red is 0x1.
 * Four of the sixteen masks are palindromes and survive the confusion -- None, All,
 * green|blue and red|alpha -- so a driver that got this backwards would still pass any
 * test built out of "write everything" and "write nothing".
 */
_Static_assert((int)MTLBlendFactorZero == 0 && (int)MTLBlendFactorOne == 1 &&
		   (int)MTLBlendFactorSourceColor == 2 &&
		   (int)MTLBlendFactorOneMinusSourceColor == 3 &&
		   (int)MTLBlendFactorSourceAlpha == 4 &&
		   (int)MTLBlendFactorOneMinusSourceAlpha == 5 &&
		   (int)MTLBlendFactorDestinationColor == 6 &&
		   (int)MTLBlendFactorOneMinusDestinationColor == 7 &&
		   (int)MTLBlendFactorDestinationAlpha == 8 &&
		   (int)MTLBlendFactorOneMinusDestinationAlpha == 9 &&
		   (int)MTLBlendFactorSourceAlphaSaturated == 10,
	       "MTLBlendFactor's served values are not where air_metal.c's table has them");
_Static_assert((int)MTLBlendFactorBlendColor == 11 &&
		   (int)MTLBlendFactorOneMinusBlendColor == 12 &&
		   (int)MTLBlendFactorBlendAlpha == 13 &&
		   (int)MTLBlendFactorOneMinusBlendAlpha == 14 &&
		   (int)MTLBlendFactorSource1Color == 15 &&
		   (int)MTLBlendFactorOneMinusSource1Color == 16 &&
		   (int)MTLBlendFactorSource1Alpha == 17 &&
		   (int)MTLBlendFactorOneMinusSource1Alpha == 18,
	       "MTLBlendFactor's refused values are not where air_metal.c's refusals name "
	       "them, so a refusal would name the wrong factor");
_Static_assert((int)MTLBlendOperationAdd == 0 && (int)MTLBlendOperationSubtract == 1 &&
		   (int)MTLBlendOperationReverseSubtract == 2 &&
		   (int)MTLBlendOperationMin == 3 && (int)MTLBlendOperationMax == 4,
	       "MTLBlendOperation is not the identity air_metal.c's table states it is");
_Static_assert((int)MTLBlitOptionDepthFromDepthStencil == RWA_BLIT_DEPTH_FROM_DEPTH_STENCIL &&
		   (int)MTLBlitOptionStencilFromDepthStencil == RWA_BLIT_STENCIL_FROM_DEPTH_STENCIL,
	       "MTLBlitOption's bits are not air_metal.h's");
_Static_assert((int)MTLColorWriteMaskNone == 0 && (int)MTLColorWriteMaskAlpha == 1 &&
		   (int)MTLColorWriteMaskBlue == 2 && (int)MTLColorWriteMaskGreen == 4 &&
		   (int)MTLColorWriteMaskRed == 8 && (int)MTLColorWriteMaskAll == 0xf,
	       "MTLColorWriteMask's bits are not the reverse of Gallium's colormask, which "
	       "is what air_metal.c's table is");

/*
 * AND THE SHAPE OF THE TWO STRUCTS THIS FILE TYPES OUT BY HAND, which is the bug this
 * port has paid for twice: a primitive type that arrived as 1871292816, and struct
 * air_resource growing by eight bytes so that every resource after the first was read
 * eight bytes early.
 *
 * The numbers below are the same numbers asserted in tools/mesa/air/air_metal.c against
 * the library's own definitions. Neither file can see the other's structs, so this is
 * not a comparison -- it is two independent statements of one agreement, and an edit to
 * one side alone fails to build on that side. The offsets are asserted as well as the
 * sizes, because the whole discipline here is that a new field goes on the END: a field
 * inserted in the middle keeps the size and moves everything after it, which is exactly
 * the failure that is invisible.
 */
_Static_assert(sizeof(struct rwa_color_blend) == 32 &&
		   sizeof(struct rwa_render_shape) == 1052 &&
		   offsetof(struct rwa_render_shape, vertex_attribute) == 48 &&
		   offsetof(struct rwa_render_shape, vertex_layout) == 420 &&
		   offsetof(struct rwa_render_shape, color_blend) == 792 &&
		   offsetof(struct rwa_render_shape, color_blend_count) == 1048,
	       "struct rwa_render_shape here is not the shape air_metal.c asserts: a field "
	       "was added in the middle, or only one of the two copies was rebuilt");
_Static_assert(sizeof(struct rwa_render_info) == 116 &&
		   offsetof(struct rwa_render_info, vertex_argbuf_mask) == 100 &&
		   offsetof(struct rwa_render_info, blend_enabled_mask) == 108,
	       "struct rwa_render_info here is not the shape air_metal.c asserts, and this "
	       "one the LIBRARY writes into: too short is a buffer overrun");

/*
 * WHOSE SENTENCE THIS IS. Every line this driver writes goes through here, and the reason
 * is an attribution that could not be made: a boot's log held
 *
 *     hakiosmetal: fragment buffer 2 at offset 1164: ...
 *     hakiosmetal: no drawable: pixel format 500 is not one ...
 *
 * one after the other, and four or five Metal clients were alive in that boot (backboardd,
 * SpringBoard, chronod and this port's own application). The drawable refusal was pinned on
 * backboardd only by reading QuartzCore's own os_log line beside it, which is a guess, and
 * the offset refusals could not be attributed at all. A driver is a library: its lines are
 * written by somebody else's process, and the process is the first thing a reader needs.
 *
 * So the prefix is `hakiosmetal[progname pid]:`, built once per process -- getprogname()
 * is the name launchd or the shell gave it, which is what the log's other lines carry too.
 *
 * It flushes, for the reason RW_ONCE below flushes: stdio to a console is block-buffered,
 * the processes that reach these sites are the ones that then abort, and a line written and
 * not flushed dies with the process. One flush per sentence costs nothing next to the draw
 * that provoked it.
 */
static void rw_print(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* and the one method this driver installs into Metal's own function class, whose reason
 * is a measurement and is written where it is done (the end of this file) */
static void ensure_function_encoder(void);
static void ensure_stitchable(void);   /* dtvmetal_ci=: the [[stitchable]] reflection */
static BOOL rw_stitchable_enabled(void);

/*
 * Where this process's lines go, besides stderr: the console, which is the kernel's log and the bench's UART. Apple's
 * Sandbox refuses /dev/console to WindowServer and to every sandboxed app, and under the strict profile the window
 * server's lines were nowhere at all (m27-hw-195: a wallpaper left half black, and no word on why). Such a process gets
 * a pipe instead, and a thread that hands each line to the system's log: `log show --predicate 'subsystem ==
 * "com.darwintv.metal"'`. The writing end never blocks and never raises SIGPIPE: a line may be lost, a frame may not.
 */
static void *
rw_lines_to_the_log(void *reading)
{
	int fd = (int)(intptr_t)reading;
	os_log_t log = os_log_create("com.darwintv.metal", "driver");
	char line[1000];
	size_t held = 0;
	ssize_t got;

	pthread_setname_np("dtvmetal.log");
	while ((got = read(fd, line + held, sizeof(line) - 1 - held)) > 0 || (got < 0 && errno == EINTR)) {
		char *start = line, *end;
		if (got < 0) {
			continue;
		}
		held += (size_t)got;
		line[held] = '\0';
		while ((end = strchr(start, '\n')) != NULL) {
			*end = '\0';
			os_log(log, "%{public}s", start);
			start = end + 1;
		}
		held -= (size_t)(start - line);
		if (held == sizeof(line) - 1) {   /* longer than a line may be: said in pieces */
			os_log(log, "%{public}s", start);
			held = 0;
		}
		memmove(line, start, held);
	}
	close(fd);
	return NULL;
}

static int
rw_console_open(void)
{
	int ends[2], fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	pthread_t thread;

	if (fd >= 0 || isatty(STDERR_FILENO) || pipe(ends) != 0) {
		return fd;
	}
	for (int i = 0; i < 2; i++) {
		(void)fcntl(ends[i], F_SETFD, FD_CLOEXEC);
	}
	(void)fcntl(ends[1], F_SETFL, O_NONBLOCK);
	(void)fcntl(ends[1], F_SETNOSIGPIPE, 1);
	if (pthread_create(&thread, NULL, rw_lines_to_the_log, (void *)(intptr_t)ends[0]) != 0) {
		close(ends[0]);
		close(ends[1]);
		return -1;
	}
	pthread_detach(thread);
	return ends[1];
}

static int
rw_console(void)
{
	static int console = -1;
	static dispatch_once_t once;

	dispatch_once(&once, ^{ console = rw_console_open(); });
	return console;
}

static void
rw_print(const char *fmt, ...)
{
	static char who[96];
	va_list ap;

	int console = rw_console();
	char line[704];   /* (stats+ is the longest: RW_STATS_LINE_MAX, its two tails and `who`) */
	int at;

	if (who[0] == '\0') {
		const char *prog = getprogname();
		snprintf(who, sizeof(who), "dtvmetal[%s %d]", prog != NULL ? prog : "?", (int)getpid());
	}
	/* to the console as well as stderr: a daemon's stderr (backboardd's, where CoreAnimation draws)
	 * goes nowhere under launchd, and the console is the kernel's log */
	at = snprintf(line, sizeof(line), "%s: ", who);
	va_start(ap, fmt);
	vsnprintf(line + at, sizeof(line) - (size_t)at, fmt, ap);
	va_end(ap);
	fputs(line, stderr);
	fflush(stderr);
	if (console >= 0 && !isatty(STDERR_FILENO)) {
		(void)write(console, line, strlen(line));
	}
}

/* Whether this process has attached an OpenGL context to a window (-newGLDrawable). */
static _Atomic bool rw_gl_in_a_window;

/* gldrawable.m's lines */
static void
rw_gl_line(const char *line)
{
	rw_print("%s", line);
}

/*
 * A selector this driver does not know, answered instead of thrown. Metal's own classes
 * grow private methods with every release, and CoreAnimation calls them without asking
 * -respondsToSelector: first: Darwin 26's -[MTLCommandBuffer setResponsibleTaskIDs:count:]
 * ended backboardd 29 times in one boot, each one a reboot's worth of finding out. So every
 * class of this driver takes an unknown message, says once which one it was, and returns 0
 * (nil, NO). A method that matters will show up in the log as the first thing to implement;
 * one that does not costs nothing.
 */
static NSMethodSignature *
rw_tolerant_signature(id self, SEL _cmd, SEL selector)
{
	struct objc_super up = { self, class_getSuperclass(object_getClass(self)) };
	NSMethodSignature *(*super_sig)(struct objc_super *, SEL, SEL) = (void *)objc_msgSendSuper;
	NSMethodSignature *sig = super_sig(&up, _cmd, selector);
	char types[64] = "q@:";
	const char *name = sel_getName(selector);

	if (sig != nil) {
		return sig;
	}
	for (const char *at = name; *at != '\0' && strlen(types) < sizeof(types) - 1; at++) {
		if (*at == ':') {
			strcat(types, "q");
		}
	}
	return [NSMethodSignature signatureWithObjCTypes:types];
}

static void
rw_tolerant_forward(id self, SEL _cmd, NSInvocation *invocation)
{
	(void)_cmd;
	static NSMutableSet *said;
	static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
	NSString *name = [NSString stringWithFormat:@"%s %s", class_getName(object_getClass(self)),
	    sel_getName(invocation.selector)];
	/* a zero of any return size up to 64 bytes: small structs and floats as well as an id or an integer */
	uint8_t zeros[64] = { 0 };
	NSUInteger length = invocation.methodSignature.methodReturnLength;
	BOOL first;

	os_unfair_lock_lock(&lock);
	if (said == nil) {
		said = [NSMutableSet new];
	}
	first = ![said containsObject:name];
	[said addObject:name];
	os_unfair_lock_unlock(&lock);
	if (first) {
		rw_print("not implemented: -[%s], answered with 0 (the first time it was sent)\n",
		    name.UTF8String);
	}
	/* Only a method that returns something gets a value: a void one has a return length of 0, which passed the
	 * old `<= 8` test, and -[NSInvocation setReturnValue:] on a void signature ends in brk #1
	 * (CoreFoundation+0x5f87c) -- QuartzCore's -[DtvMetalTexture didModifyData] killed the first WindowServer of
	 * m27-mu-50 there with SIGTRAP (reports/night-a section 4). */
	const char *type = invocation.methodSignature.methodReturnType;

	while (type != NULL && *type != '\0' && strchr("rnNoORV", *type) != NULL) {
		type++;   /* const, in, inout, out, bycopy, byref, oneway */
	}
	if (length != 0 && length <= sizeof(zeros) && type != NULL && *type != 'v') {
		[invocation setReturnValue:zeros];
	}
}

__attribute__((constructor)) static void
rw_make_tolerant(void)
{
	static const char *names[] = { "DtvMetalDevice", "DtvMetalBuffer", "DtvMetalTexture",
		"DtvMetalSampler", "DtvMetalDepthStencilState", "DtvMetalComputePipeline",
		"DtvMetalRenderPipeline", "DtvMetalCommandQueue", "DtvMetalCommandBuffer",
		"DtvMetalRenderEncoder", "DtvMetalComputeEncoder", "DtvMetalBlitEncoder",
		"DtvMetalArgumentEncoder", "DtvMetalHeap", "DtvMetalGLDrawable",
		"DtvMetalBinaryArchive" };

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		Class c = objc_getClass(names[i]);

		if (c == Nil) {
			continue;
		}
		class_addMethod(c, @selector(methodSignatureForSelector:), (IMP)rw_tolerant_signature, "@@::");
		class_addMethod(c, @selector(forwardInvocation:), (IMP)rw_tolerant_forward, "v@:@");
	}
}

static struct {
	void *handle;
	struct rwa_device *(*device_open)(char *, size_t);
	void (*device_close)(struct rwa_device *);
	const char *(*device_name)(struct rwa_device *);
	struct rwa_buffer *(*buffer_create)(struct rwa_device *, size_t, char *, size_t);
	void *(*buffer_map)(struct rwa_buffer *);
	size_t (*buffer_size)(struct rwa_buffer *);
	void (*buffer_destroy)(struct rwa_buffer *);
	struct rwa_compute *(*compute_create)(struct rwa_device *, const void *, size_t,
					      const char *, struct rwa_compute_info *, char *,
					      size_t);
	void (*compute_destroy)(struct rwa_compute *);
	struct rwa_texture *(*texture_view_range)(struct rwa_texture *, const struct rwa_texture_range *, char *,
						  size_t);
	struct rwa_texture *(*texture_create)(struct rwa_device *,
					      const struct rwa_texture_shape *, char *, size_t);
	int (*texture_write)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
			     const unsigned[3], const void *, size_t, char *, size_t);
	int (*texture_read)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
			    const unsigned[3], void *, size_t, char *, size_t);
	int (*depth_read)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
			  const unsigned[3], float *, uint8_t *, char *, size_t);
	void (*texture_destroy)(struct rwa_texture *);
	struct rwa_sampler *(*sampler_create)(struct rwa_device *,
					      const struct rwa_sampler_state *, char *, size_t);
	void (*sampler_destroy)(struct rwa_sampler *);
	int (*dispatch)(struct rwa_compute *, const struct rwa_bindings *,
			const unsigned[3], const unsigned[3], char *, size_t);
	int (*dispatch_buffers)(struct rwa_compute *, const struct rwa_bindings *,
				const struct rwa_buffer_bind *, unsigned, const unsigned[3],
				const unsigned[3], char *, size_t);
	void (*threadgroup_memory)(struct rwa_compute *, unsigned);
	void (*threadgroup_memory_at)(struct rwa_compute *, unsigned, unsigned);
	void (*grid_threads)(struct rwa_compute *, const unsigned[3]);
	unsigned (*compute_textures_written)(const struct rwa_compute *);
	unsigned (*render_patch_vertices)(const struct rwa_render *);
	int (*clear_pass)(struct rwa_texture *const *, unsigned, unsigned, const float (*)[4],
			  struct rwa_texture *, const float *, const unsigned *, char *, size_t);
	int (*clear_pass_levels)(struct rwa_texture *const *, const unsigned *, const unsigned *, unsigned,
				 unsigned, const float (*)[4], struct rwa_texture *, const float *,
				 const unsigned *, char *, size_t);
	int (*texture_copy)(struct rwa_texture *, unsigned, unsigned, const unsigned[3], const unsigned[3],
			    struct rwa_texture *, unsigned, unsigned, const unsigned[3], char *, size_t);
	int (*buffer_copy)(struct rwa_buffer *, size_t, struct rwa_buffer *, size_t, size_t, char *, size_t);
	int (*buffer_fill)(struct rwa_buffer *, size_t, size_t, uint8_t, char *, size_t);
	int (*buffer_texture_copy)(struct rwa_buffer *, size_t, size_t, size_t, struct rwa_texture *, unsigned,
				   unsigned, const unsigned[3], const unsigned[3], int, unsigned, char *, size_t);
	int (*generate_mipmaps)(struct rwa_texture *, char *, size_t);
	int (*module_argbufs)(struct rwa_device *, const void *, size_t, const char *,
			      struct rwa_argbuf_layout *, unsigned, unsigned *, char *,
			      size_t);
	struct dtv_reflection_calls reflection;   /* neither needs the lock of MESA() */
	int (*argbuf_encode_buffer)(struct rwa_buffer *, size_t, unsigned,
				    struct rwa_buffer *, size_t, char *, size_t);
	int (*argbuf_encode_texture)(struct rwa_buffer *, size_t, unsigned,
				     struct rwa_texture *, char *, size_t);
	int (*argbuf_encode_sampler)(struct rwa_buffer *, size_t, unsigned,
				     struct rwa_sampler *, char *, size_t);
	unsigned (*argbuf_encoded_members)(const struct rwa_buffer *, size_t);
	struct rwa_render *(*render_create)(struct rwa_device *, const void *, size_t,
					    const char *, const void *, size_t, const char *,
					    const struct rwa_render_shape *,
					    struct rwa_render_info *, char *, size_t);
	void (*render_destroy)(struct rwa_render *);
	void (*set_pipe_lock)(void (*)(void), void (*)(void));
	void (*stage_in_register)(const void *, size_t, const struct rwa_stage_in *);
	void (*render_times)(const struct rwa_render *, double *);
	int (*render_draw)(struct rwa_render *, const struct rwa_draw *, char *, size_t);
	struct rwa_depth_stencil *(*depth_stencil_create)(struct rwa_device *,
							  const struct rwa_depth_stencil_state *,
							  char *, size_t);
	void (*depth_stencil_destroy)(struct rwa_depth_stencil *);
	int (*finish)(struct rwa_device *, char *, size_t);
	int (*render_argument)(const struct rwa_render *, int, unsigned, struct rwa_argument *); /* (optional) */
	/* rwa_probe_last_samples: the samples the last draw passed, with RWA_PROBE (optional) */
	uint64_t (*probe_samples)(void);
	uint64_t (*probe_prims)(void);
	void (*draw_wait)(int);
	/* rwa_buffer_wait: looked up but NOT required. A library without it has waited for each
	 * dispatch when it returns, whatever the kernel has. */
	void (*buffer_wait)(struct rwa_buffer *, int);
	/* dtvmetal_fence=1 (rw_fence_mode): not required, and without one of them it stays off */
	int (*texture_copy_out)(struct rwa_texture *, struct rwa_texture *, char *, size_t);   /* (dtvmetal_gpuout) */
	/* dtvfbdamage: not required, the surfaces are then copied whole, out and to the screen */
	int (*texture_copy_out_changed)(struct rwa_texture *, struct rwa_texture *, char *, size_t);
	void (*surface_seed)(struct rwa_device *, uint32_t, uint32_t);
	int (*queued)(const struct rwa_device *);
	struct rwa_fence *(*flush_fence)(struct rwa_device *, char *, size_t);
	int (*fence_wait)(struct rwa_fence *, char *, size_t);
	void (*fence_destroy)(struct rwa_fence *);
	struct rwa_reading *(*reading_create)(struct rwa_texture *);
	void (*reading_read)(struct rwa_reading *, unsigned, unsigned, void *, size_t);
	void (*reading_destroy)(struct rwa_reading *);
	void (*constants_register)(const void *, size_t, const struct rwa_constant *, unsigned);
	/* rwa_linked_register: what a pipeline links into a stage (MTLLinkedFunctions) */
	void (*linked_register)(const void *, size_t, const struct rwa_linked_function *, unsigned);
	/* rwa_gpu_stats: the GPU's totals since the process started, for dtvmetal_stats.
	 * Looked up but NOT required, like drawing: a library too old to have it is a real
	 * state of this work, and the line then says "gpu -" rather than the driver refusing
	 * to load. */
	int (*gpu_stats)(struct rwa_gpu_stats *);
	/* rwa_shader_cache_stats: the disk cache's hits and misses since the process
	 * started, for the second line's tail. Looked up but NOT required, like
	 * gpu_stats: a library too old to have it leaves the tail saying "cache -". */
	void (*shader_cache_stats)(uint64_t *, uint64_t *);
	/* rwa_bounds_stats: the small draws narrowed, for the end of the second line. Looked up
	 * but NOT required either: that line then ends before them. */
	void (*bounds_stats)(struct rwa_bounds_stats *);
	/* rwa_translation_stats: the shaders translated and those the disk gave, after it; NULL
	 * in an older library */
	void (*translation_stats)(struct rwa_translation_stats *);
	/* occlusion queries (setVisibilityResultMode:offset:): looked up but not required */
	struct rwa_query *(*query_begin)(struct rwa_device *, char *, size_t);
	void (*query_end)(struct rwa_query *);
	int (*query_result)(struct rwa_query *, uint64_t *, char *, size_t);
} mesa;

static BOOL
rw_queries_available(void)
{
	return mesa.query_begin != NULL && mesa.query_end != NULL && mesa.query_result != NULL;
}

#ifndef DTV_AIR_LIBRARY   /* (tests/metal_queue_host.m has its own) */
#define DTV_AIR_LIBRARY dtv_air_library(air_path, sizeof(air_path))
#endif

/* Loaded once, and its absence is an answer rather than a crash: without the GPU there is
 * no library worth loading, and the device object still has to exist. */
static bool
mesa_available(void)
{
	static bool tried;

	if (tried) {
		return mesa.handle != NULL;
	}
	tried = true;
	/* Mesa's own messages to the console, where these lines go: a daemon's stderr reaches nobody, and
	 * the v3d compiler names what it cannot compile only in its log before it aborts ("Unknown NIR
	 * ALU inst", logs/uart_20261208-152746.log). Read once, when Mesa first logs; a value already set
	 * is kept. */
	/* boot-args dtvmetal_stderr=1 (this process's stderr to the console: the v3d compiler's own dumps
	 * go there) and dtvmetal_v3d_debug=FLAGS (V3D_DEBUG, read when the screen is made: nir, qpu, cl, vs...) */
	{
		char args[1024] = "";
		size_t sz = sizeof(args) - 1;
		const char *at;
		if (dtv_boot_args(args, &sz) == 0) {
			if (strstr(args, "dtvmetal_stderr=1") != NULL) {
				int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
				if (fd >= 0) {
					dup2(fd, STDERR_FILENO);
					close(fd);
				}
			}
			if ((at = strstr(args, "dtvmetal_v3d_debug=")) != NULL) {
				char flags[128];
				size_t n = strcspn(at + 19, " ");
				snprintf(flags, sizeof(flags), "%.*s", (int)MIN(n, sizeof(flags) - 1), at + 19);
				setenv("V3D_DEBUG", flags, 1);
				rw_print("V3D_DEBUG=%s\n", flags);
			}
			/* boot-arg dtvmetal_print_cs=SUBSTR: which compute kernels the library prints the
			 * NIR and the resource list of (RWA_PRINT_CS, air_metal.c) -- "1" or "*" for all
			 * of them, else a substring of the entry point's name. Set and not replaced: a
			 * value the process's own environment already has wins. */
			if ((at = strstr(args, "dtvmetal_print_cs=")) != NULL) {
				char which[128];
				size_t n = strcspn(at + strlen("dtvmetal_print_cs="), " ");
				snprintf(which, sizeof(which), "%.*s",
				         (int)MIN(n, sizeof(which) - 1), at + strlen("dtvmetal_print_cs="));
				setenv("RWA_PRINT_CS", which, 0);
				rw_print("RWA_PRINT_CS=%s\n", which);
			}
		}
	}
	if (!isatty(STDERR_FILENO)) {
		char pipe_name[32];
		int fd = rw_console();
		bool tty = fd >= 0 && isatty(fd);
		snprintf(pipe_name, sizeof(pipe_name), "/dev/fd/%d", fd);
		setenv("MESA_LOG_FILE", fd < 0 || tty ? "/dev/console" : pipe_name, 0);
	}
	/* boot-args dtvmetal_sync=1 and dtvmetal_white=1: the library's probes (RWA_PROBE, air_metal.c) -- the
	 * samples each draw passed, and an opaque white fragment stage in place of every pipeline's */
	{
		char args[1024] = "";
		size_t sz = sizeof(args) - 1;
		if (dtv_boot_args(args, &sz) == 0) {
			int probe = (strstr(args, "dtvmetal_sync=1") != NULL ? 1 : 0) |
				    (strstr(args, "dtvmetal_white=1") != NULL ? 2 : 0);
			if (probe != 0) {
				char value[4];
				snprintf(value, sizeof(value), "%d", probe);
				setenv("RWA_PROBE", value, 0);
				rw_print("library probes on (RWA_PROBE=%d)\n", probe);
			}
		}
	}
	char air_path[1024] = "";
	(void)air_path;
	mesa.handle = dlopen(DTV_AIR_LIBRARY, RTLD_NOW);
	if (mesa.handle == NULL) {
		rw_print("no compiler library: %s\n", dlerror());
		return false;
	}
	*(void **)&mesa.device_open = dlsym(mesa.handle, "rwa_device_open");
	*(void **)&mesa.device_close = dlsym(mesa.handle, "rwa_device_close");
	*(void **)&mesa.device_name = dlsym(mesa.handle, "rwa_device_name");
	*(void **)&mesa.buffer_create = dlsym(mesa.handle, "rwa_buffer_create");
	*(void **)&mesa.buffer_map = dlsym(mesa.handle, "rwa_buffer_map");
	*(void **)&mesa.buffer_size = dlsym(mesa.handle, "rwa_buffer_size");
	*(void **)&mesa.buffer_destroy = dlsym(mesa.handle, "rwa_buffer_destroy");
	*(void **)&mesa.compute_create = dlsym(mesa.handle, "rwa_compute_create");
	*(void **)&mesa.compute_destroy = dlsym(mesa.handle, "rwa_compute_destroy");
	*(void **)&mesa.texture_create = dlsym(mesa.handle, "rwa_texture_create");
	/* looked up but NOT required, like depth_read below -- a library without it is older than
	 * this driver, and a view is then refused by name where it is asked for rather than
	 * answered with one of other texels. */
	*(void **)&mesa.texture_view_range = dlsym(mesa.handle, "rwa_texture_view_range");
	*(void **)&mesa.texture_write = dlsym(mesa.handle, "rwa_texture_write");
	*(void **)&mesa.texture_read = dlsym(mesa.handle, "rwa_texture_read");
	*(void **)&mesa.depth_read = dlsym(mesa.handle, "rwa_depth_read");
	*(void **)&mesa.texture_destroy = dlsym(mesa.handle, "rwa_texture_destroy");
	*(void **)&mesa.sampler_create = dlsym(mesa.handle, "rwa_sampler_create");
	*(void **)&mesa.sampler_destroy = dlsym(mesa.handle, "rwa_sampler_destroy");
	*(void **)&mesa.dispatch = dlsym(mesa.handle, "rwa_dispatch");
	/* The argument-buffer calls, looked up but NOT required, for the reason drawing is
	 * not required: a library without them is a real state of this work, and the
	 * encoder says so when an application asks for one rather than the driver refusing
	 * to load. What must not happen is answering an encoder and then binding nothing,
	 * so -newArgumentEncoder... checks for these before it makes one. */
	*(void **)&mesa.dispatch_buffers = dlsym(mesa.handle, "rwa_dispatch_buffers");
	*(void **)&mesa.threadgroup_memory = dlsym(mesa.handle, "rwa_threadgroup_memory");
	*(void **)&mesa.threadgroup_memory_at = dlsym(mesa.handle, "rwa_threadgroup_memory_at");
	*(void **)&mesa.grid_threads = dlsym(mesa.handle, "rwa_grid_threads");
	*(void **)&mesa.compute_textures_written = dlsym(mesa.handle, "rwa_compute_textures_written");
	*(void **)&mesa.render_patch_vertices = dlsym(mesa.handle, "rwa_render_patch_vertices");
	*(void **)&mesa.clear_pass = dlsym(mesa.handle, "rwa_clear_pass");
	*(void **)&mesa.clear_pass_levels = dlsym(mesa.handle, "rwa_clear_pass_levels");
	*(void **)&mesa.texture_copy = dlsym(mesa.handle, "rwa_texture_copy");
	*(void **)&mesa.buffer_copy = dlsym(mesa.handle, "rwa_buffer_copy");
	*(void **)&mesa.buffer_fill = dlsym(mesa.handle, "rwa_buffer_fill");
	*(void **)&mesa.buffer_texture_copy = dlsym(mesa.handle, "rwa_buffer_texture_copy");
	*(void **)&mesa.generate_mipmaps = dlsym(mesa.handle, "rwa_texture_generate_mipmaps");
	*(void **)&mesa.module_argbufs = dlsym(mesa.handle, "rwa_module_argbufs");
	*(void **)&mesa.reflection.read = dlsym(mesa.handle, "rwa_module_reflect");
	*(void **)&mesa.reflection.free = dlsym(mesa.handle, "rwa_reflection_free");
	*(void **)&mesa.argbuf_encode_buffer = dlsym(mesa.handle, "rwa_argbuf_encode_buffer");
	*(void **)&mesa.argbuf_encode_texture = dlsym(mesa.handle, "rwa_argbuf_encode_texture");
	*(void **)&mesa.argbuf_encode_sampler = dlsym(mesa.handle, "rwa_argbuf_encode_sampler");
	*(void **)&mesa.argbuf_encoded_members = dlsym(mesa.handle,
						       "rwa_argbuf_encoded_members");
	/* Drawing is looked up but not required: a compiler library that can compute and not
	 * yet draw is a real state of this work, and the driver says so when asked to draw
	 * rather than refusing to exist. */
	*(void **)&mesa.render_create = dlsym(mesa.handle, "rwa_render_create");
	*(void **)&mesa.render_destroy = dlsym(mesa.handle, "rwa_render_destroy");
	*(void **)&mesa.render_draw = dlsym(mesa.handle, "rwa_render_draw");
	/* Depth likewise: a library that can draw and not test depth is a real state of
	 * this work, and -newDepthStencilStateWithDescriptor: says so when it is asked
	 * rather than the driver refusing to load. */
	*(void **)&mesa.depth_stencil_create = dlsym(mesa.handle, "rwa_depth_stencil_create");
	*(void **)&mesa.depth_stencil_destroy = dlsym(mesa.handle, "rwa_depth_stencil_destroy");
	*(void **)&mesa.finish = dlsym(mesa.handle, "rwa_finish");
	*(void **)&mesa.render_argument = dlsym(mesa.handle, "rwa_render_argument");
	*(void **)&mesa.probe_samples = dlsym(mesa.handle, "rwa_probe_last_samples");
	*(void **)&mesa.probe_prims = dlsym(mesa.handle, "rwa_probe_last_prims");
	*(void **)&mesa.draw_wait = dlsym(mesa.handle, "rwa_draw_wait");
	*(void **)&mesa.buffer_wait = dlsym(mesa.handle, "rwa_buffer_wait");
	*(void **)&mesa.texture_copy_out = dlsym(mesa.handle, "rwa_texture_copy_out");
	*(void **)&mesa.texture_copy_out_changed = dlsym(mesa.handle, "rwa_texture_copy_out_changed");
	*(void **)&mesa.surface_seed = dlsym(mesa.handle, "rwa_surface_seed");
	*(void **)&mesa.queued = dlsym(mesa.handle, "rwa_queued");
	*(void **)&mesa.flush_fence = dlsym(mesa.handle, "rwa_flush_fence");
	*(void **)&mesa.fence_wait = dlsym(mesa.handle, "rwa_fence_wait");
	*(void **)&mesa.fence_destroy = dlsym(mesa.handle, "rwa_fence_destroy");
	*(void **)&mesa.reading_create = dlsym(mesa.handle, "rwa_reading_create");
	*(void **)&mesa.reading_read = dlsym(mesa.handle, "rwa_reading_read");
	*(void **)&mesa.reading_destroy = dlsym(mesa.handle, "rwa_reading_destroy");
	*(void **)&mesa.constants_register = dlsym(mesa.handle, "rwa_constants_register");
	*(void **)&mesa.linked_register = dlsym(mesa.handle, "rwa_linked_register");
	/* the GPU's totals for the dtvmetal_stats line: looked up but not required (air_metal.h) */
	*(void **)&mesa.gpu_stats = dlsym(mesa.handle, "rwa_gpu_stats");
	/* the disk cache's totals for the second line's tail: looked up but not required (air_metal.h) */
	*(void **)&mesa.shader_cache_stats = dlsym(mesa.handle, "rwa_shader_cache_stats");
	*(void **)&mesa.bounds_stats = dlsym(mesa.handle, "rwa_bounds_stats");
	*(void **)&mesa.translation_stats = dlsym(mesa.handle, "rwa_translation_stats");
	*(void **)&mesa.query_begin = dlsym(mesa.handle, "rwa_query_begin");
	*(void **)&mesa.query_end = dlsym(mesa.handle, "rwa_query_end");
	*(void **)&mesa.query_result = dlsym(mesa.handle, "rwa_query_result");
	/* the lock on the library's Gallium context, handed to it: with it a render pipeline is
	 * made outside the lock and the translation does not hold up the draws (air_metal.h) */
	*(void **)&mesa.set_pipe_lock = dlsym(mesa.handle, "rwa_set_pipe_lock");
	*(void **)&mesa.render_times = dlsym(mesa.handle, "rwa_render_times");
	*(void **)&mesa.stage_in_register = dlsym(mesa.handle, "rwa_stage_in_register");
	if (mesa.set_pipe_lock != NULL) {
		mesa.set_pipe_lock(rw_pipe_enter, rw_pipe_leave);
	}
	/* draws are waited for once a command buffer (-commit), not one by one */
	if (mesa.draw_wait != NULL && mesa.finish != NULL) {
		MESA_VOID(draw_wait, false);
	}
	if (mesa.device_open == NULL || mesa.compute_create == NULL || mesa.dispatch == NULL ||
	    mesa.texture_create == NULL || mesa.sampler_create == NULL) {
		/* rwa_dispatch's arguments changed when textures were added to the contract, so
		 * an older library would be called with the wrong shape of argument and do
		 * something arbitrary. Refusing it outright is the only safe reading of a
		 * missing rwa_texture_create. */
		rw_print("the compiler library is missing calls the contract names, "
		         "so it is older than this driver and will not be used\n");
		dlclose(mesa.handle);
		mesa.handle = NULL;
		return false;
	}
	return true;
}

/*
 * PER-SECOND COUNTERS OF WHAT A FRAME COSTS: boot-arg dtvmetal_stats=N (this
 * directory's README.md has the line and what each figure does not include).
 *
 * Off -- absent, 0, or out of 1..60 -- nothing is counted and each counted place
 * costs one test of the static below. On, one line is printed through rw_print at
 * the end of a command buffer's run when at least N seconds have passed since the
 * last one, so an idle desktop prints nothing, and the first line after an idle
 * time says the real elapsed time rather than N. The counters are atomic because
 * -dtvRunWork holds the context lock but several threads may hash or copy: no lock
 * is added to a path that has none today. Only the printing of a line is
 * serialized, by its own small lock and outside the context lock, so that writing
 * a line never delays another thread's run.
 */
static struct rw_stats rw_counters;
static os_unfair_lock rw_stats_print_lock = OS_UNFAIR_LOCK_INIT;
/* mach_absolute_time() of the last line printed; 0 until the first run */
static uint64_t rw_stats_last;

/* boot-arg dtvmetal_stats=N, read once as the other boot arguments are: N seconds
 * between two lines, 1 to 60; anything else is off. The key starts the arguments or
 * follows a space, as the other readers in this file have it. */
static int
rw_stats_period(void)
{
	static int seconds = -1;

	if (seconds < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;
		long value = 0;

		if (dtv_boot_args(args, &size) == 0 &&
		    (at = strstr(args, "dtvmetal_stats=")) != NULL && (at == args || at[-1] == ' ') &&
		    at[strlen("dtvmetal_stats=")] >= '0' && at[strlen("dtvmetal_stats=")] <= '9') {
			value = strtol(at + strlen("dtvmetal_stats="), NULL, 10);
		}
		seconds = value < 1 || value > 60 ? 0 : (int)value;
		if (seconds > 0) {
			rw_print("dtvmetal_stats=%d: a line of what a frame costs every %d s, at the end "
				 "of a command buffer's run\n", seconds, seconds);
		}
	}
	return seconds;
}

/* Nanoseconds since a mach_absolute_time() reading. stats.h counts nanoseconds and the clock
 * counts ticks, which are not the same thing on these machines: 54 MHz on the Pi 5, 18.5 ns a
 * tick. */
static uint64_t
rw_stats_ns_since(uint64_t t0)
{
	mach_timebase_info_data_t tb;

	mach_timebase_info(&tb);
	return (mach_absolute_time() - t0) * tb.numer / tb.denom;
}

/* Nanoseconds between two mach_absolute_time() readings, for an interval both of whose ends
 * were read before the call that is timed (rw_stats_ns_since reads the clock itself, for an
 * interval that ends now). */
static uint64_t
rw_stats_ns_between(uint64_t t0, uint64_t t1)
{
	mach_timebase_info_data_t tb;

	mach_timebase_info(&tb);
	return (t1 - t0) * tb.numer / tb.denom;
}

/* mach_absolute_time() of the last run's end, where -dtvRunWork releases the context lock;
 * 0 until a run has ended. Written inside the lock at the end of a run and read just after
 * the next run has taken it, so the lock's own ordering is what makes the pair safe -- it
 * takes no lock of its own. */
static uint64_t rw_stats_run_end;

/* The time from the last run's end to this one's start -- the second line's "away"
 * (stats.h) -- added at the start of a run, when the counters are on. The first run has no
 * previous one and adds nothing. */
static void
rw_stats_run_begin(uint64_t t0)
{
	mach_timebase_info_data_t tb;

	if (rw_stats_run_end == 0) {
		return;
	}
	mach_timebase_info(&tb);
	rw_stats_away(&rw_counters, (t0 - rw_stats_run_end) * tb.numer / tb.denom);
}

/* " | bounds N of M, T us": of the M draws since the last line, the N given where they land for a
 * scissor, and the time that took (rwa_bounds, air_metal.h). Under rw_stats_print_lock. */
static const char *
rw_stats_bounds(char *text, size_t size)
{
	static struct rwa_bounds_stats last;
	struct rwa_bounds_stats now;

	text[0] = 0;
	if (mesa.bounds_stats != NULL) {
		mesa.bounds_stats(&now);
		snprintf(text, size, " | bounds %llu of %llu, %llu us",
			 now.by[RWA_BOUNDS_NARROWED] - last.by[RWA_BOUNDS_NARROWED],
			 now.draws - last.draws, (now.ns - last.ns) / 1000);
		last = now;
	}
	return text;
}

/* " | air N from disk X ms, M made Y ms": the shaders translated since the last line, and those
 * whose translation the disk gave (rwa_translation_stats). Under rw_stats_print_lock. */
static const char *
rw_stats_translations(char *text, size_t size)
{
	static struct rwa_translation_stats last;
	struct rwa_translation_stats now;

	text[0] = 0;
	if (mesa.translation_stats != NULL) {
		mesa.translation_stats(&now);
		snprintf(text, size, " | air %llu from disk %llu ms, %llu made %llu ms",
			 now.disk - last.disk, (now.disk_ns - last.disk_ns) / 1000000,
			 now.made - last.made, (now.made_ns - last.made_ns) / 1000000);
		last = now;
	}
	return text;
}

/* Count one command buffer's run and, when at least the period has passed since the
 * last line, print it. Called at the end of -dtvRunWork, outside the context lock,
 * next to rw_say_slow_buffer: the same clock (mach_absolute_time) and the same t0,
 * taken after the wait for the context. */
static void
rw_stats_end_run(unsigned draws, unsigned dispatches, unsigned blits, uint64_t t0)
{
	int period = rw_stats_period();
	mach_timebase_info_data_t tb;
	struct rw_stats_line line;
	struct rwa_gpu_stats gpu_now = { 0 };
	const struct rwa_gpu_stats *gpu = NULL;
	struct rw_cache_stats cache_now = { 0 };
	const struct rw_cache_stats *cache = NULL;
	uint64_t now, elapsed_ns;
	char text[RW_STATS_LINE_MAX + 1], bounds[80], translations[120];

	if (period == 0) {
		return;
	}
	mach_timebase_info(&tb);
	now = mach_absolute_time();
	rw_stats_run(&rw_counters, draws, dispatches, blits, (now - t0) * tb.numer / tb.denom);

	os_unfair_lock_lock(&rw_stats_print_lock);
	if (rw_stats_last == 0) {
		rw_stats_last = now;   /* the first line comes one period after the first run */
	}
	elapsed_ns = (now - rw_stats_last) * tb.numer / tb.denom;
	if (elapsed_ns < (uint64_t)period * 1000000000ull) {
		os_unfair_lock_unlock(&rw_stats_print_lock);
		return;
	}
	rw_stats_last = now;
	/* the GPU's totals through the library, which takes no lock and needs none (only
	 * atomic reads); absent in a library too old to have rwa_gpu_stats, or -1 on a
	 * screen with no V3D: the line then says "gpu -" */
	if (mesa.gpu_stats != NULL && mesa.gpu_stats(&gpu_now) == 0) {
		gpu = &gpu_now;
	}
	/* the disk cache's totals through the library, same shape as the GPU's: absent
	 * in a library too old to have rwa_shader_cache_stats, and the tail then says
	 * "cache -" */
	if (mesa.shader_cache_stats != NULL) {
		mesa.shader_cache_stats(&cache_now.hits, &cache_now.misses);
		cache = &cache_now;
	}
	rw_stats_snapshot(&rw_counters, &line, gpu, cache);
	line.elapsed_ns = elapsed_ns;
	rw_stats_format(text, sizeof(text), &line);
	rw_print("%s\n", text);
	/* the second line, right after the first (stats.h): where the run's processor time
	 * went, which the first line's counters do not name */
	rw_stats_format2(text, sizeof(text), &line);
	rw_print("%s%s%s\n", text, rw_stats_bounds(bounds, sizeof(bounds)),
		 rw_stats_translations(translations, sizeof(translations)));
	os_unfair_lock_unlock(&rw_stats_print_lock);
}

/*
 * Say a thing once, per place that says it.
 *
 * Every method of this driver that declines to do something is called by a daemon that will
 * call it again on the next frame, so a line per call buries the log that matters and a
 * silent return tells us nothing at all. One line the first time a site is reached is what
 * names the feature the system actually wanted -- which is the whole value of answering
 * "no" instead of being absent: an absent selector aborts the daemon and says nothing, an
 * answer that refuses keeps it running AND leaves its name in the log.
 *
 * And it is flushed, because the measurement says it has to be: searching every log in
 * `logs/` for four different RW_ONCE strings -- the GPU priority, the one ring, the texture
 * view, the resource ID -- finds them **zero** times, while plain printf lines from these
 * same files are in every boot. The processes that reach these sites are the ones that then
 * abort (backboardd aborted 43 times in logs/214841-run.log), and stdio to a console is
 * block-buffered, so a line written and not flushed dies with the process. That is a
 * suspicion with evidence rather than a proof -- the sites may also simply never have been
 * reached -- and the flush is what makes the next boot able to tell the two apart: a line
 * that is now still missing was never reached. One flush per site per process costs nothing;
 * a diagnostic that has never once been seen costs the whole point of writing it.
 */
#define RW_ONCE(...)							\
	do {								\
		static BOOL rw_said_;					\
									\
		if (!rw_said_) {					\
			rw_said_ = YES;					\
			rw_print(__VA_ARGS__);				\
		}							\
	} while (0)

/*
 * A sentence that is true every time it is reached and says nothing new after the first: print
 * it, then only on powers of two, carrying the count. The window server asks this driver for a
 * two-plane YCbCr drawable 862 times in a boot, and 862 identical lines pushed the rest of that
 * boot out of the loader's log, which keeps the first 256 KB and the last megabyte. A refusal
 * that drowns the evidence of what it refused is a worse instrument than a quiet one.
 */
#define RW_AGAIN(...)							\
	do {								\
		static unsigned long rw_times_;				\
									\
		++rw_times_;						\
		if ((rw_times_ & (rw_times_ - 1)) == 0) {		\
			rw_print(__VA_ARGS__);				\
			if (rw_times_ > 1) {				\
				rw_print("  ... and that is the %lu'th "\
					 "time\n", rw_times_);		\
			}						\
		}							\
	} while (0)

/*
 * A BLEND LINE, deduplicated the way a repeated refusal is -- but on the CONTENT and not on
 * the call site, which is the difference between this and RW_AGAIN above.
 *
 * These lines are the measurement this driver exists to make, and they repeat enormously:
 * the window server built 127 pipelines in logs/080121-run.log and printed 240 attachment
 * lines, and there were THIRTEEN DISTINCT ONES among them. One boot of Resident Evil 4
 * would be a different order of magnitude -- 7 879 modules in its library -- and the
 * loader keeps the first 256 KB of a log and the last megabyte and drops the middle, which
 * is how 862 identical drawable refusals once pushed out the lines saying whether the game
 * had launched at all.
 *
 * So a line is printed the first time its exact content is seen and then on powers of two
 * of that content's own count, carrying the count. RW_AGAIN cannot do this: its counter is
 * per call site, so it would have suppressed twelve of those thirteen as if they were
 * repetitions of the first.
 *
 * Returns whether it printed, so the caller can attach the pipeline's LABEL to a line that
 * is new -- the label is what names the blend mode, and one per distinct configuration is
 * the whole of what it has to say.
 *
 * 32 entries is more than twice the thirteen a whole boot of the compositor produced, and
 * past it every further distinct line shares one counter rather than being dropped: a table
 * that silently stopped reporting would be the same instrument failure as the flood.
 */
static bool
rw_blend_line(unsigned attachment, unsigned format, const struct rwa_color_blend *b)
{
	static struct {
		unsigned attachment, format;
		struct rwa_color_blend b;
		unsigned long times;
	} seen[32];
	static unsigned nseen;
	static unsigned long beyond;
	unsigned long *times = NULL;

	for (unsigned i = 0; i < nseen; i++) {
		if (seen[i].attachment == attachment && seen[i].format == format &&
		    memcmp(&seen[i].b, b, sizeof(*b)) == 0) {
			times = &seen[i].times;
			break;
		}
	}
	if (times == NULL && nseen < sizeof(seen) / sizeof(seen[0])) {
		seen[nseen].attachment = attachment;
		seen[nseen].format = format;
		seen[nseen].b = *b;
		times = &seen[nseen].times;
		nseen++;
	}
	if (times == NULL) {
		times = &beyond;
	}
	if ((++*times & (*times - 1)) != 0) {
		return false;
	}
	rw_print("blend: attachment %u format %u blend %u rgb %u/%u op %u alpha %u/%u op %u "
	         "writeMask 0x%x\n", attachment, format, b->blending_enabled,
	         b->source_rgb_blend_factor, b->destination_rgb_blend_factor,
	         b->rgb_blend_operation, b->source_alpha_blend_factor,
	         b->destination_alpha_blend_factor, b->alpha_blend_operation, b->write_mask);
	if (*times > 1) {
		rw_print("  ... and that is the %lu'th pipeline asking for exactly that%s\n",
		         *times, times == &beyond ? ", counting every configuration past the "
		                                    "thirty-two this keeps apart" : "");
	}
	return true;
}

/* The same, for what the LIBRARY made of it: four distinct lines in that whole boot. */
static void
rw_blend_result(unsigned enabled_mask, unsigned write_masks)
{
	static struct { unsigned enabled, masks; unsigned long times; } seen[16];
	static unsigned nseen;
	static unsigned long beyond;
	unsigned long *times = NULL;

	for (unsigned i = 0; i < nseen; i++) {
		if (seen[i].enabled == enabled_mask && seen[i].masks == write_masks) {
			times = &seen[i].times;
			break;
		}
	}
	if (times == NULL && nseen < sizeof(seen) / sizeof(seen[0])) {
		seen[nseen].enabled = enabled_mask;
		seen[nseen].masks = write_masks;
		times = &seen[nseen].times;
		nseen++;
	}
	if (times == NULL) {
		times = &beyond;
	}
	if ((++*times & (*times - 1)) != 0) {
		return;
	}
	rw_print("blend: the library blends attachments 0x%x and writes 0x%08x (four Gallium "
	         "bits per attachment, R 0x1 .. A 0x8)\n", enabled_mask, write_masks);
	if (*times > 1) {
		rw_print("  ... and that is the %lu'th pipeline it made that of\n", *times);
	}
}

/* The private base class. Only what is used of it is declared, and nothing of its layout.
 * -init is its own (its method list has it); -initWithAcceleratorPort: is abstract there,
 * which is precisely the invitation this file accepts. */
@interface _MTLDevice : NSObject
- (instancetype)init;
- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily;
@end

/* The private bases this driver stands on. Only what is used of each is declared, and
 * nothing of any layout. The designated initialisers are the ones Apple's own driver sends
 * to super (read out of IOGPUMetalCommandQueue 0x1ec16da90, IOGPUMetalCommandEncoder
 * 0x1ec171d14 and AGXA11FamilyComputePipeline 0x2092477e0), which is a better authority
 * than a guess at what an init of this kind ought to be called. */
@interface _MTLObjectWithLabel : NSObject
- (instancetype)init;
@end

@interface _MTLResource : _MTLObjectWithLabel
@end

@interface _MTLCommandQueue : _MTLObjectWithLabel
- (instancetype)initWithDevice:(id)device descriptor:(id)descriptor;
- (NSUInteger)maxCommandBufferCount;
@end

@interface _MTLCommandBuffer : _MTLObjectWithLabel
- (instancetype)initWithQueue:(id)queue
	   retainedReferences:(BOOL)retained
	 synchronousDebugMode:(BOOL)synchronous;
@end

@interface _MTLCommandEncoder : _MTLObjectWithLabel
- (instancetype)initWithCommandBuffer:(id)commandBuffer;
/* Declared because it is CALLED: that initialiser retains the command buffer and this is the
 * only thing that gives it back (see -[DtvMetalRenderEncoder endEncoding]). */
- (void)endEncoding;
@end

@interface _MTLComputePipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
- (NSString *)label;
@end

@interface _MTLRenderPipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end

/*
 * The depth/stencil state's base class, and it is one of the good ones: everything but four
 * methods is Apple's and works for us. Read out of the cache the way the rest of this driver
 * was (tools/metal/absmeth.py over `_MTLDepthStencilState`, 10 selectors):
 *
 *   - -initWithDevice:depthStencilDescriptor: (0x181a29b38) is REAL and is the designated
 *     initialiser. It validates the descriptor field by field -- depthCompareFunction and
 *     each face's stencilCompareFunction, stencilFailureOperation, depthFailureOperation and
 *     depthStencilPassOperation are each compared against 8 and reported through
 *     MTLReportFailure when out of range -- then sends `init` to super
 *     (objc_msgSendSuper2), retains the device into _device and copies the descriptor's
 *     label into _label. It also asserts isKindOfClass: on both arguments (_MTLDevice for
 *     the device, MTLDepthStencilDescriptorInternal for the descriptor) and REPORTS rather
 *     than refuses: the failure paths branch back into the chain and the object is built
 *     either way.
 *   - -device and -label are ivar reads, so they work once that initialiser has run;
 *     -description, -formattedDescription: and -dealloc are Apple's.
 *   - -readsDepth, -writesDepth, -readsStencil, -writesStencil (0x181b1b5e0 and its three
 *     neighbours) are two-instruction NIL-STUBS: they answer NO. Those four are the whole of
 *     <MTLDepthStencilStateSPI> beyond the public protocol, and for a state that does write
 *     depth, NO is a false statement about this object -- so they are the four this driver
 *     overrides, out of the descriptor it was given.
 */
@interface _MTLDepthStencilState : NSObject
- (instancetype)initWithDevice:(id)device depthStencilDescriptor:(id)descriptor;
@end

/* The sampler has a real base class that owes its protocol nothing, and the initialiser
 * AGXA11FamilySampler sends to super (0x20930f0f0 -> 0x181a2d414). */
@interface _MTLSamplerState : NSObject
- (instancetype)initWithDevice:(id)device samplerDescriptor:(id)descriptor;
- (id)device;
@end

/*
 * The one struct Metal reads out of a device by raw pointer, and the one answer on this
 * device that cannot be a refusal. Nothing here is guessed: the name and all three field
 * types are Apple's own, out of the type encoding MTLDeviceSPI records for the method
 * (`tools/metal/protometh.py`, joined to `absmeth.py` by implementation address):
 *
 *     -targetDeviceInfo    r^{MTLTargetDeviceArch=QI*}16@0:8
 *
 * so this declaration makes our method's recorded encoding the same string as Apple's,
 * rather than a `^v` that happens to pass in the same register. Which field means what was
 * read separately, off the readers -- see -targetDeviceInfo.
 */
struct MTLTargetDeviceArch {
	uint64_t target;      /* +0x00: nothing on this path reads it; Apple's own branch writes 0 */
	uint32_t version;     /* +0x08: the second half of MTLCompilerCache::Version{1, version} */
	char *name;           /* +0x10: formatted into "<pipelinelib>/pipelines.%s", never nil */
};

/* The offsets are the point of the struct, so they are checked rather than trusted: 0x10 is
 * the offset in the instruction that crashed without this answer. */
_Static_assert(sizeof(struct MTLTargetDeviceArch) == 24 &&
	       __builtin_offsetof(struct MTLTargetDeviceArch, version) == 0x8 &&
	       __builtin_offsetof(struct MTLTargetDeviceArch, name) == 0x10,
	       "Metal reads the name at +0x10 (0x181a3ca3c) and the version at +0x8");

@interface DtvMetalDevice : _MTLDevice {
	io_service_t _acceleratorService;   /* the IOAcceleratorES service Metal handed us */
	id _acceleratorServiceObject;       /* macOS: the MTLIOAccelService Metal hands -_setAcceleratorService: */
	struct rwa_device *_mesa;           /* Mesa's screen and context, or NULL */
	BOOL _assertions;                   /* Metal's own assertion switch, stored for it */
	struct MTLTargetDeviceArch _target;     /* answered by pointer; see -targetDeviceInfo */
	char _targetName[96];               /* the bytes _target.name points at, inside the object */
	id _architecture;                   /* Darwin 26: -targetDeviceArchitecture's object, made once */
}
/* Not part of any Metal protocol: how this driver's own objects reach the compiler. */
- (struct rwa_device *)mesaDevice;
/* Two SPI method names of _MTLDevice, declared here rather than imported from a private
 * header (there is none). macOS 13.5's Metal sends -_setAcceleratorService: to the device it
 * has just built from this bundle, after -initWithAcceleratorPort: and before MTLAddDevice,
 * and asks -acceleratorPort for the service again; SkyLight then matches a display's
 * accelerator by that answer, and _MTLDevice's own returns 0. */
- (void)_setAcceleratorService:(id)service;
- (io_service_t)acceleratorPort;
/* and the argument encoder of one function's `[[buffer(n)]]` set, which the method this
 * driver installs into Metal's own _MTLFunction forwards to (the end of this file says
 * why it has to): the layout is read out of the function's own bitcode, which is the one
 * thing Metal has here and its reflection has not. */
- (id)dtvArgumentEncoderForFunction:(id)function bufferIndex:(NSUInteger)index;
@end

/* Declaring both MTLDeviceSPI and MTLDevice is the gate both assertions in MTLAddDevice read
 * (measured on tvOS 16.6 in ADR 0013 step 1). Done at +load for the bundle case and again
 * before first use. */
static void
ensure_spi(Class cls)
{
	Protocol *spi = objc_getProtocol("MTLDeviceSPI");
	Protocol *dev = objc_getProtocol("MTLDevice");

	if (spi == NULL) {
		rw_print("MTLDeviceSPI is not in this process yet; "
		         "MTLAddDevice would abort\n");
	} else if (!class_conformsToProtocol(cls, spi) && !class_addProtocol(cls, spi)) {
		rw_print("class_addProtocol(MTLDeviceSPI) refused\n");
	}
	if (dev == NULL) {
		rw_print("MTLDevice is not in this process yet; "
		         "MTLAddDevice would abort\n");
	} else if (!class_conformsToProtocol(cls, dev) && !class_addProtocol(cls, dev)) {
		rw_print("class_addProtocol(MTLDevice) refused\n");
	}
	/* and the one method of Metal's OWN function class this driver has to answer: it is
	 * installed here for the same reason the protocol is declared here, and the whole of
	 * why it is installed at all is at the end of this file. */
	ensure_function_encoder();
	ensure_stitchable();
}

#define RW_MAX_BUFFERS 32

@class DtvMetalCommandQueue;
@class DtvMetalWork;

@interface DtvMetalComputePipeline : _MTLComputePipelineState {
	DtvMetalDevice *_owner;
	struct rwa_compute *_compute;
	struct rwa_compute_info _info;
	NSArray *_linked;   /* the linked functions, in the library's order (rw_register_linked) */
	/* the function's name and the descriptor's label, kept because a trace line has to say
	 * which kernel ran and neither is answerable once the pipeline exists: the base class
	 * does not keep the function, and the descriptor is the caller's to release. */
	NSString *_name, *_label;
}
- (void)dtvSetLinked:(NSArray *)linked;
/* the name of the function, "?"; the descriptor's label, "-" when it had none */
- (const char *)dtvName;
- (const char *)dtvLabel;
@end

/*
 * VISIBLE FUNCTION TABLES. A function handle is a linked function's place in its pipeline's
 * list, plus one (rw_register_linked); a table is a buffer of eight-byte handles, which an encoder
 * binds at the table's index as it binds a buffer, and which the library reads where the shader
 * takes a function out of it (nir_air.h, function_tables). CoreImage's ubershader calls its
 * kernels so.
 */
@interface DtvMetalFunctionHandle : NSObject {
	id _device, _function;
	uint64_t _handle;
}
- (instancetype)initWithDevice:(id)device function:(id)function handle:(uint64_t)handle;
- (uint64_t)dtvHandle;
@end

@interface DtvMetalVisibleFunctionTable : NSObject {
	id _device, _buffer;
	NSUInteger _count;
	NSString *_label;
}
- (instancetype)initWithDevice:(id)device count:(NSUInteger)count;
- (id)dtvBuffer;
@end

/*
 * Binary archives (MTLPipelineOptionFailOnBinaryArchiveMiss, after Pectin 9750be57, MIT):
 * _MTLDevice's own returns an _MTLBinaryArchive whose add* methods fail silently against our
 * nil compiler. Ours marks itself filled once any add* is called, so a pipeline built with
 * FailOnBinaryArchiveMiss misses on an empty or foreign archive and builds on a filled one.
 */
@interface DtvMetalBinaryArchive : NSObject {
	DtvMetalDevice *_device;
	NSString *_label;
	BOOL _filled;
}
- (instancetype)initWithDevice:(DtvMetalDevice *)device;
- (BOOL)dtvFilled;
@end

/* the handle of `function` among `linked`, as functionHandleWithFunction: answers it */
static id
rw_function_handle(id device, NSArray *linked, id function)
{
	NSUInteger k = [linked indexOfObjectIdenticalTo:function];
	if (k == NSNotFound && [function respondsToSelector:@selector(name)]) {
		for (NSUInteger i = 0; i < [linked count]; i++) {
			if ([[linked[i] name] isEqualToString:[function name]]) {
				k = i;
				break;
			}
		}
	}
	if (k == NSNotFound) {
		return nil;   /* a function the pipeline does not link: Metal answers nil as well */
	}
	return [[[DtvMetalFunctionHandle alloc] initWithDevice:device function:function
							   handle:k + 1] autorelease];
}

/* One recorded dispatch. Metal's rule is that nothing runs until the command buffer is
 * committed, so an encoder records and the command buffer runs; dispatching at encode time
 * would be less code and would quietly reorder work. */
@interface DtvMetalComputePipeline (DtvMetalInternal)
- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device
			     compute:(struct rwa_compute *)compute
				info:(const struct rwa_compute_info *)info
			  descriptor:(id)descriptor
				name:(NSString *)name;
- (struct rwa_compute *)compute;
@end

@class DtvMetalCommandBuffer;
struct rw_cb_entry;

@interface DtvMetalCommandQueue : _MTLCommandQueue
- (dispatch_semaphore_t)dtvFlights;
- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device descriptor:(id)descriptor;
- (void)dtvEnqueue:(DtvMetalCommandBuffer *)buffer;
- (BOOL)dtvCommitAsync:(DtvMetalCommandBuffer *)buffer work:(void (^)(void))work;
- (void)dtvCommitSync:(DtvMetalCommandBuffer *)buffer;
- (void)dtvDropEnqueued:(DtvMetalCommandBuffer *)buffer;
@end

@interface DtvMetalCommandBuffer : _MTLCommandBuffer {
@public
	/* Owned by _queue->_orderLock: non-NULL while this buffer sits in the queue's
	 * enqueue-order list; _orderDone prevents a late -enqueue after -commit. */
	struct rw_cb_entry *_orderEntry;
	BOOL _orderDone;
}
- (instancetype)initWithDtvQueue:(DtvMetalCommandQueue *)queue;
- (void)recordWork:(DtvMetalWork *)work;
- (NSUInteger)dtvWorkCount;
- (id)device;
- (void)dtvMarkEnqueued;
- (void)dtvMarkHeld;
- (void)dtvEnsureRan;
- (void)dtvRunWork;
- (void)dtvWaitRan:(const char *)what;
@end

@interface DtvMetalComputeEncoder : _MTLCommandEncoder
- (instancetype)initWithDtvCommandBuffer:(DtvMetalCommandBuffer *)commandBuffer;
@end

@interface DtvMetalBlitEncoder : _MTLCommandEncoder
- (instancetype)initWithDtvCommandBuffer:(DtvMetalCommandBuffer *)commandBuffer;
@end

@interface DtvMetalRenderEncoder : _MTLCommandEncoder
- (instancetype)initWithDtvCommandBuffer:(DtvMetalCommandBuffer *)commandBuffer
				  descriptor:(id)descriptor;
/* Every form of every draw method records through this one, indexed or not: the thirteen
 * lines that copy the encoder's state into the work item are the same either way, and two
 * copies of them are how one form ends up carrying state the other does not. */
- (void)recordDraw:(NSUInteger)primitive
       vertexStart:(NSUInteger)start
	     count:(NSUInteger)count
       indexBuffer:(id)indexBuffer
	 indexType:(NSUInteger)indexType
       indexOffset:(NSUInteger)indexOffset
	baseVertex:(NSInteger)baseVertex
     instanceCount:(NSUInteger)instances
      baseInstance:(NSUInteger)baseInstance;
@end

#define RW_BISECT_GROUPS 6
#define RW_BISECT_PHASE 5

static uint64_t rw_bisect_start(void);     /* boot-arg metal_bisect (see -runDraw:) */
/* the names of metal_bisect_names, or of /usr/local/share/dtv-metal/bisect.txt (one a line), as "a,b,c"; "" if none */
static const char *
rw_bisect_names(void)
{
	static char names[4096];
	static int known;

	if (!known) {
		char args[1024] = { 0 }, *at;
		size_t size = sizeof(args) - 1;
		FILE *f;

		known = 1;
		if (dtv_boot_args(args, &size) == 0 && (at = strstr(args, "dtvmetal_bisect_names=")) != NULL) {
			at += strlen("dtvmetal_bisect_names=");
			for (size_t i = 0; at[i] && at[i] != ' ' && i < sizeof(names) - 1; i++) {
				names[i] = at[i];
			}
		} else if (strstr(args, "dtvmetal_bisect=") != NULL && (f = fopen("/usr/local/share/dtv-metal/bisect.txt", "r")) != NULL) {
			char line[256];
			size_t n = 0;

			while (fgets(line, sizeof(line), f) != NULL) {
				size_t l = strcspn(line, "\r\n ");

				if (l == 0 || n + l + 2 >= sizeof(names)) {
					continue;
				}
				if (n) {
					names[n++] = ',';
				}
				memcpy(names + n, line, l);
				n += l;
			}
			fclose(f);
		}
	}
	return names;
}
/* how many phases: RW_BISECT_GROUPS, or the number of names in metal_bisect_names */
static int
rw_bisect_phases(void)
{
	static int phases;

	if (phases == 0) {
		char args[1024] = { 0 }, *at;
		size_t size = sizeof(args) - 1;

		phases = RW_BISECT_GROUPS;
		(void)args; (void)at; (void)size;
		if (*rw_bisect_names()) {
			phases = 1;
			for (const char *c = rw_bisect_names(); *c; c++) {
				phases += *c == ',';
			}
		}
	}
	return phases;
}
static int
rw_bisect_within(void)
{
	static int known, group = -1;

	if (!known) {
		char args[1024] = { 0 }, *at;
		size_t size = sizeof(args) - 1;

		known = 1;
		if (dtv_boot_args(args, &size) == 0 && (at = strstr(args, "dtvmetal_bisect_group=")) != NULL) {
			group = atoi(at + strlen("dtvmetal_bisect_group="));
		}
	}
	return group;
}

@interface DtvMetalRenderPipeline : _MTLRenderPipelineState {
	DtvMetalDevice *_owner;
	struct rwa_render *_render;
	struct rwa_render_info _info;
	NSArray *_linked;   /* the fragment stage's linked functions (rw_register_linked) */
@public
	unsigned _bisectGroup;          /* boot-arg metal_bisect: which group of pipelines it is in (its label's hash) */
	char _names[128];               /* "vertex/fragment" function names, for boot-arg metal_sync's log */
	char _traceLabel[96];           /* the descriptor's label, for the lines that name a draw's pipeline */
	char _traceBlend[256];          /* and what it does with each target, for the trace of the draws */
}
- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device
			   render:(struct rwa_render *)render
			     info:(const struct rwa_render_info *)info
		       descriptor:(id)descriptor;
- (struct rwa_render *)render;
- (void)dtvSetLinked:(NSArray *)linked;
/* Not part of any Metal protocol: whether this pipeline's fragment shader stores to
 * [[depth]], which only whoever read the shader knows. A pass without a depth attachment
 * drops those writes -- Metal's own behaviour -- and a draw that says so is the difference
 * between a measurement and a colour attachment holding its clear value. */
- (BOOL)writesDepth;
/* Which buffer indices this pipeline's vertex stage FETCHES ATTRIBUTES from, one bit
 * each, and how many slots that covers. Metal has ONE table behind
 * -setVertexBuffer:offset:atIndex: and both the vertex descriptor's layouts and the
 * stage's [[buffer(n)]] arguments read out of it, so the encoder cannot know which an
 * index is until it knows the pipeline -- and this is what the draw splits the table
 * with. Zero for a stage that fetches nothing, which is every pipeline this driver drew
 * before the layout existed. */
- (unsigned)vertexStreamMask;
- (unsigned)vertexStreamCount;
/* And the element array the compiler library built out of the descriptor and the module's
 * own interface: how many, and which Metal [[attribute(n)]] each one is. The order is the
 * shader's driver_location order and not Metal's attribute order (docs/metal.md 10.44), so
 * these two are the only way a caller can read that mapping back instead of trusting it --
 * which is what metal_drv_test --draw-attrib prints beside its pixels. Not part of any
 * Metal protocol; Metal's own pipeline reflection would report the same thing. */
- (unsigned)vertexElementCount;
- (unsigned)vertexElementAttribute:(unsigned)index;
@end

@interface DtvMetalWork : NSObject {
@public
	DtvMetalComputePipeline *pipeline;
	DtvMetalRenderPipeline *render;      /* set instead for a draw */
	id color[8];
	unsigned colorCount;
	unsigned colorLevel[8], colorSlice[8];  /* each attachment's mip level and slice */
	float clearColor[8][4];
	unsigned clearMask;
	BOOL clearOnly;                 /* a pass that drew nothing: its load actions alone */
	BOOL clears;
	/* the depth/stencil attachment of the pass, its two load actions and the state
	 * bound when the draw was encoded. Separate flags per aspect because Metal keeps
	 * two attachment descriptors over one texture and a pass that clears the depth and
	 * keeps the stencil is ordinary. */
	id depth;
	id depthStencilState;
	float clearDepth;
	unsigned clearStencil;
	BOOL clearsDepth, clearsStencil;
	unsigned stencilReference[2];
	float depthRange[2];
	BOOL hasDepthRange;
	float viewport[4];              /* x, y, width, height; hasViewport NO: the whole attachment */
	BOOL hasViewport;
	unsigned scissor[4];
	BOOL hasScissor;
	unsigned primitive, vertexStart, vertexCount;
	/* the index buffer of an indexed draw and the three numbers that come with it in
	 * the same Metal call; indexBuffer nil is -drawPrimitives:, and then vertexCount
	 * counts vertices rather than indices */
	id indexBuffer;
	unsigned indexType;
	size_t indexBufferOffset;
	int baseVertex;
	unsigned instanceCount, baseInstance;
	id vertexBuffers[RW_MAX_BUFFERS];
	size_t vertexBufferOffsets[RW_MAX_BUFFERS];
	unsigned vertexBufferCount;
	id buffers[RW_MAX_BUFFERS];
	/* Metal's own `offset:` for each of them, which until argument buffers existed was
	 * refused at the encoder as unimplemented. It is RECORDED here and judged at the
	 * draw instead, because which indices may carry one is the pipeline's answer: a
	 * member of an argument buffer has its own offset and a buffer argument still has
	 * none. */
	size_t bufferOffsets[RW_MAX_BUFFERS];
	id textures[RW_MAX_BUFFERS];
	id samplers[RW_MAX_BUFFERS];
	float samplerLod[RW_MAX_BUFFERS][2];    /* an encoder's LOD clamp for that sampler ... */
	BOOL samplerClamped[RW_MAX_BUFFERS];    /* ... when it set one */
	BOOL retained;                  /* -retainResources has run: dealloc gives them back */
	unsigned count, textureCount, samplerCount;
	unsigned groups[3], size[3];
	unsigned threads[3];            /* -dispatchThreads:'s count when the groups do not divide it, or 0 */
	/* An indirect draw or dispatch: where its arguments are, read when the work runs and not
	 * when it is recorded -- a kernel earlier in the same command buffer may be what writes
	 * them, and the work runs in order, each dispatch waited for (rwa_dispatch). */
	id indirectBuffer;
	size_t indirectOffset;
	/* the encoder's raster state at the draw (rwa_draw.cull_mode and after) */
	unsigned cullMode, winding, fillMode, depthClamp;
	BOOL openGLClip;                /* rwa_draw.opengl_clip */
	float depthBias[3];
	unsigned threadgroupBytes[32];  /* -setThreadgroupMemoryLength:atIndex:, by index */
	/* a blit (DtvMetalBlitEncoder): which kind, from what to what, where */
	unsigned blit;
	id blitFrom, blitTo;
	unsigned fromSlice, fromLevel, fromOrigin[3], blitSize[3], toSlice, toLevel, toOrigin[3];
	size_t fromOffset, toOffset, blitBytes, bytesPerRow, bytesPerImage;
	uint8_t fillValue;
	unsigned blitOptions;           /* MTLBlitOption, of a copy between a buffer and a texture */
	float blendColor[4];            /* the encoder's at the draw (rwa_draw.blend_color) */
	/* occlusion queries (setVisibilityResultMode:offset:), after Project Malum 1e73950d (MIT) */
	id visibilityBuffer;
	size_t visibilityOffset;
	unsigned visibilityMode;        /* 0 disabled, 1 boolean, 2 counting */
	BOOL visibilityAccumulate;      /* MTLVisibilityResultTypeAccumulate */
	BOOL visibilityOnly;            /* named place with no draw */
	uint64_t visibilityPass;        /* non-zero id tying works of one render pass */
}
- (void)retainResources;
/* the textures the GPU writes for this work, into out[RW_MAX_BUFFERS]; how many */
- (unsigned)dtvWrittenTextures:(id *)out;
@end

/*
 * Where the pixels of one plane of a surface are. A surface of one picture has no planes (the count is 0) and
 * answers for itself; a video's has two, the brightness of every pixel and the colour of every fourth one, and
 * macOS 27's own wallpaper is such a video ('x420', 3840x2160). false when there is no such plane or no pixels.
 */
struct rw_plane {
	uint8_t *base;
	size_t row, width, height, element;
};

static bool
rw_surface_plane(IOSurfaceRef surface, size_t plane, struct rw_plane *out)
{
	size_t planes = IOSurfaceGetPlaneCount(surface);

	if (planes == 0) {
		*out = (struct rw_plane){ IOSurfaceGetBaseAddress(surface), IOSurfaceGetBytesPerRow(surface),
					  IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface),
					  IOSurfaceGetBytesPerElement(surface) };
		return plane == 0 && out->base != NULL && out->row != 0;
	}
	if (plane >= planes) {
		return false;
	}
	*out = (struct rw_plane){ IOSurfaceGetBaseAddressOfPlane(surface, plane),
				  IOSurfaceGetBytesPerRowOfPlane(surface, plane),
				  IOSurfaceGetWidthOfPlane(surface, plane), IOSurfaceGetHeightOfPlane(surface, plane),
				  IOSurfaceGetBytesPerElementOfPlane(surface, plane) };
	return out->base != NULL && out->row != 0;
}

/*
 * MTLHeap. Not one big allocation suballocated -- every resource made from it is an ordinary
 * buffer or texture of this device, its own Mesa allocation -- but an ACCOUNTING object over
 * the descriptor's size: an allocation that does not fit what is left is refused (nil, as
 * Metal does), and the space comes back when the resource is released. The offsets are
 * bookkeeping in that accounting space (heap_account.h), not addresses in a shared
 * mapping: a resource that is made aliasable gives its space back at once, and keeps its memory.
 *
 * The base is _MTLObjectWithLabel and not _MTLResource: a heap is not a resource, and this
 * base is what gives -label/-setLabel: (Apple's own _MTLHeap descends from it too, through
 * _MTLAllocation on macOS 27 and directly on macOS 13). The MTLHeap conformance is declared
 * at +load the way the buffer declares MTLBuffer.
 */
@interface DtvMetalHeap : _MTLObjectWithLabel {
	DtvMetalDevice *_owner;
	struct rw_heap_account _account;   /* the free ranges and the used bytes */
	os_unfair_lock _lock;
}
- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device size:(NSUInteger)size;
/* account `size` bytes at `align`: YES and the offset, or NO when nothing left fits */
- (BOOL)dtvTake:(NSUInteger)size align:(NSUInteger)align offset:(NSUInteger *)offset;
/* give back what -dtvTake:align:offset: took; called from the resource's -dealloc */
- (void)dtvGiveBack:(NSUInteger)offset size:(NSUInteger)size;
/* acceleration structures are refused by the device by name; a heap answers the same refusal */
- (id)dtvRefuseAccelerationStructure;
/* the MTLHeap members, declared here so the device's -newHeapWithDescriptor: can read them
 * before this class's implementation is reached; the conformance itself is declared at +load */
- (id)device;
- (NSUInteger)size;
- (NSUInteger)usedSize;
- (NSUInteger)currentAllocatedSize;
- (NSUInteger)storageMode;
- (NSUInteger)cpuCacheMode;
- (NSUInteger)hazardTrackingMode;
- (NSUInteger)resourceOptions;
- (NSUInteger)type;
- (NSUInteger)allocatedSize;
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment;
- (NSUInteger)setPurgeableState:(NSUInteger)state;
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options;
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options offset:(NSUInteger)offset;
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor;
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset;
- (id)newAccelerationStructureWithSize:(NSUInteger)size;
- (id)newAccelerationStructureWithSize:(NSUInteger)size offset:(NSUInteger)offset;
- (id)newAccelerationStructureWithDescriptor:(id)descriptor;
- (id)newAccelerationStructureWithDescriptor:(id)descriptor offset:(NSUInteger)offset;
@end

struct rw_back;   /* a write-back to come (dtvmetal_fence) */

/* until no other texture's write-back to what `key` names is to come (not on the threads that make them come) */
static void rw_back_wait_for_others(uint64_t key, const void *by);
/* rw_pipe_enter, with none of them to come (dtvmetal_gpuout) */
static void rw_back_enter(uint64_t key, const void *by);
/* what a texture over a plane of a surface is over (0 for a surface without planes), for both */
static uint64_t rw_back_key(IOSurfaceRef surface, NSUInteger plane);

/* What QuartzCore marks the descriptor of a layer's texture with, not in the public headers. */
@interface MTLTextureDescriptor (DtvOfALayer)
- (BOOL)isDrawable;
- (void)setIsDrawable:(BOOL)drawable;
@end

@interface DtvMetalTexture : _MTLResource {
	DtvMetalDevice *_owner;
	struct rwa_texture *_texture;
	struct rwa_texture_shape _shape;
	/* the swizzle this texture's channels are read with: the identity on one made from a
	 * descriptor, the one a view was made with (-newTextureViewWithPixelFormat:...swizzle:) */
	MTLTextureSwizzleChannels _swizzle;
	int _responsibleProcess;   /* as on the buffer: accounting, not behaviour */
	/* a copy of a surface the GPU could not take (newTextureWithDescriptor:iosurface:plane:): the surface, and
	 * what is needed to copy it again while its owner is still drawing into it */
	IOSurfaceRef _copiedFrom;
	NSUInteger _plane;         /* which plane of it: a video's picture has two, brightness and colour */
	/* ... or of part of a buffer (-[DtvMetalBuffer newTextureWithDescriptor:offset:bytesPerRow:]) */
	id _copiedFromBuffer;
	NSUInteger _bufferOffset, _bufferRow;
	uint64_t _copiedAt, _copiedHash;
	struct rw_follow _follow;  /* what was known of the buffer when it was last looked at */
	unsigned _copiedStable;
	uint32_t _copiedSeed;      /* the surface's seed when last copied: a writer that locked it changes it */
	BOOL _copiedByGPU;         /* and the GPU made that copy, out to the surface: nobody has looked at it since */
	/* an IMPORTED surface (dtvgpu_import=1, the kernel took it as a BO): the GPU draws into
	 * the surface itself, and the surface's seed must move once the pixels are complete or
	 * the kext's dtvPresent() skips the frame (import.h's order) */
	IOSurfaceRef _importedSurface;
	struct rw_import_end _importEnd;
	/* dtvmetal_dtrace: the number this texture prints as, from the first trace that names it;
	 * a small number rather than a pointer, since a pointer says nothing across two boots */
	unsigned _traceId;
	/* dtvmetal_fence: the image a command buffer drew, for its write-back; NULL when there is none to come */
	struct rwa_reading *_reading;
	/* dtvmetal_gpuout: the surface's own memory, for the GPU to copy the image into; the surface's seed when
	 * that copy was last ordered; whether one is on its way; and whether this texture's go by the processor */
	struct rwa_texture *_out;
	uint32_t _outSeed;
	BOOL _outOrdered, _outOff;
	BOOL _shown;        /* dtvmetal_early: the display takes this surface ... */
	unsigned _asked;    /* ... asked at the 1st, 2nd, 4th ... frame until it does */
	/* made from a heap (-[DtvMetalHeap newTextureWithDescriptor:]): the heap, retained, where
	 * its bytes sit in the heap's accounting, and what they account. nil for an ordinary one */
	DtvMetalHeap *_heap;
	NSUInteger _heapOffset, _heapSize;
	atomic_bool _aliasable;   /* -makeAliasable: the heap has that space back already */
	/* a view (-newTextureViewWithPixelFormat:...): the texture it views, retained; nil otherwise. Of a view of a
	 * view, the first texture, whose memory it all is: what that one is a copy of is taken in and written back
	 * through it */
	DtvMetalTexture *_viewRoot;
	/* and the texture it was asked of, retained, with where in it the view starts (-parentTexture) */
	DtvMetalTexture *_viewOf;
	NSUInteger _viewLevel, _viewSlice;
	/* the run in which another texture over the same surface was used too (rw_this_run): the processor writes
	 * the surface in that one, as for any two (-dtvOrderCopiesOut:) */
	unsigned _sharedRun;
	BOOL _drawable;   /* made for a CAMetalLayer, which said so in its descriptor (-isDrawable) */
}
- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device
			  texture:(struct rwa_texture *)texture
			    shape:(const struct rwa_texture_shape *)shape;
/* the texture a draw into this one is written back through: itself, or the copied texture a view views */
- (DtvMetalTexture *)dtvWriteBackTexture;
/* what this run drew into the same surface, or buffer, through another texture, written back before this one is
 * looked at */
- (void)dtvTakeInOthers;
- (BOOL)dtvSharedInThisRun;
/* the texture whose memory this is: the first one a view views, or itself */
- (DtvMetalTexture *)dtvRoot;
- (void)copyFromSurface:(IOSurfaceRef)surface plane:(NSUInteger)plane;
- (void)copyFromBuffer:(id)buffer offset:(NSUInteger)offset bytesPerRow:(NSUInteger)row;
- (void)writeBackToSurface;
- (void)dtvEnterToRead;
/* dtvmetal_fence: before the run's end, and after the write-back */
- (void)dtvTakeReading;
- (void)dtvDropReading;
/* dtvmetal_gpuout: the GPU ordered to write the surface, NO when the processor has to; and what came of it */
- (BOOL)dtvOrderCopyOut;
- (void)dtvCopyOutFailed:(const char *)why;
- (BOOL)dtvCopyOutDone;
/* dtvmetal_early: whether the frame ordered into the surface may be swapped before it is there, and that it will be */
- (BOOL)dtvMayLeaveEarly;
- (void)dtvLeavesEarly;
- (void)dtvForgetCopyOut;
/* the IOSurface -writeBackToSurface writes, or NULL (dtvmetal_async keeps it in use until then) */
- (IOSurfaceRef)dtvWrittenSurface;
/* the imported IOSurface this texture draws into, or NULL; set once at creation */
- (void)dtvSetImportedSurface:(IOSurfaceRef)surface;
- (void)dtvSetDrawable:(BOOL)drawable;
- (IOSurfaceRef)dtvImportedSurface;
/* the swizzle a view was made with; set once at creation, the identity everywhere else */
- (void)dtvSetSwizzle:(MTLTextureSwizzleChannels)swizzle;
/* a view of some levels and slices of the texture, as another type, in another format and with a
 * swizzle, through the compiler library's rwa_texture_view_range */
- (id)dtvTextureViewWithPixelFormat:(NSUInteger)format
			textureType:(NSUInteger)type
			     levels:(NSRange)levels
			     slices:(NSRange)slices
			    swizzle:(MTLTextureSwizzleChannels)swizzle;
/* the run finished: move an imported surface's seed, pixels complete first; YES when it moved one */
- (BOOL)dtvFinishImportedSurface;
/* And what a trace of the draws (`dtvmetal_dtrace=N`) needs of a copy: the surface a texture is
 * a copy of, when that copy was taken and with which seed, and the number the texture prints as
 * -- given here, the first time a trace names it, and never a pointer. */
- (IOSurfaceRef)dtvCopiedSurface;
- (id)dtvCopiedBuffer;
- (uint64_t)dtvCopiedAt;
- (uint32_t)dtvCopiedSeed;
- (unsigned)dtvTraceId;
/* made from a heap: record the heap (retained), the offset and the accounted size */
- (void)dtvSetHeap:(DtvMetalHeap *)heap offset:(NSUInteger)offset size:(NSUInteger)size;
- (BOOL)dtvBack:(struct rw_back *)back;
/* dtvmetal_fence, from the program's threads and without the context's lock: before what this texture is a copy of is
 * read, or (written) before the texture is */
- (void)dtvWaitForWriteBack:(BOOL)written;
@property (readonly) struct rwa_texture *mesaTexture;
/* Not part of MTLTexture: the depth or stencil aspect of this texture, one float and one
 * byte per texel. Metal's own -getBytes: has no aspect to name and gives the depth of a texture
 * that has both, so a caller that wants the stencil too asks here. Either pointer may be NULL. */
- (BOOL)dtvReadDepth:(float *)depth
		 stencil:(uint8_t *)stencil
	      fromRegion:(MTLRegion)region;
@end

/* Both planes of a Y'CbCr surface as one render target (dtvmetal_ycbcr=1), as the program sees it. It has no texture of
 * the library's: an encoder that draws into it, or samples it, uses the target's picture (rw_ycbcr_target). */
@interface DtvMetalYCbCrTexture : DtvMetalTexture {
@public
	DtvYCbCrTarget *_target;   /* nil for a surface that cannot be one: nothing is drawn into it */
	IOSurfaceRef _surface;
}
- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device
		       descriptor:(MTLTextureDescriptor *)descriptor
			  surface:(IOSurfaceRef)surface;
@end

@interface DtvMetalSampler : _MTLSamplerState {
	struct rwa_sampler *_sampler;
	struct rwa_sampler_state _state;
	/* the same state with an encoder's LOD clamps (-mesaSamplerWithLodMin:max:), made once each */
	struct { float min, max; struct rwa_sampler *sampler; } _clamped[4];
	unsigned _clampedCount;
}
- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device
			  sampler:(struct rwa_sampler *)sampler
		       descriptor:(id)descriptor;
@property (readonly) struct rwa_sampler *mesaSampler;
- (struct rwa_sampler *)mesaSamplerWithLodMin:(float)lodMin max:(float)lodMax;
- (void)setDtvState:(const struct rwa_sampler_state *)state;
@end

@interface DtvMetalDepthStencilState : _MTLDepthStencilState {
	struct rwa_depth_stencil *_state;
	BOOL _readsDepth, _writesDepth, _readsStencil, _writesStencil;
}
@property (readonly) struct rwa_depth_stencil *mesaDepthStencil;
- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device
				state:(struct rwa_depth_stencil *)state
			   descriptor:(MTLDepthStencilDescriptor *)descriptor;
@end

/*
 * MTLArgumentEncoder. Not a writer: the records live in the compiler library with the
 * destination buffer, because the frontend has already resolved every member of every set
 * to a binding and Metal's 8-byte handles are an Apple GPU's descriptors (air_metal.h).
 * The implementation below carries the whole of why.
 */
@interface DtvMetalArgumentEncoder : NSObject
- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device
			       layout:(const struct rwa_argbuf_layout *)layout
			   fromModule:(BOOL)fromModule;
/* Not part of MTLArgumentEncoder: the mapping between Metal's [[id(n)]] and the index the
 * GPU is programmed with, so a test can read it back instead of trusting it. */
- (NSUInteger)dtvMemberCount;
- (NSUInteger)dtvMetalIndex;
- (BOOL)dtvMember:(NSUInteger)i id:(NSUInteger *)mid kind:(NSUInteger *)kind
		index:(NSUInteger *)index;
@end

@interface DtvMetalBuffer : _MTLResource {
	DtvMetalDevice *_owner;
	void *_contents;
	NSUInteger _length;
	struct rwa_buffer *_mesa; /* memory allocated by libdtv-air.dylib */
	int _responsibleProcess;  /* what <MTLResourceSPI> calls the owner, for accounting */
	const void *_callerBytes; /* newBufferWithBytesNoCopy: the caller's pages this is a copy of */
	unsigned _takenAtCommit;    /* dtvmetal_async: the -commit that last took them (-dtvTakeCallerBytesForCommit:) */
	uint64_t _callerHash;     /* ... as they were when last copied in */
	void *_taken;             /* ... and what a -commit took of them that is not copied in yet (-dtvPutTaken) */
	unsigned _callerEpoch;    /* ... and the command buffer that last looked */
	unsigned _changes;        /* what may have changed the bytes, counted for the textures over them (follow.h) */
	BOOL _contentsGiven;      /* the program has -contents, and may write there without telling */
	/* made from a heap (-[DtvMetalHeap newBufferWithLength:options:]): the heap, retained,
	 * where its bytes sit in the heap's accounting, and what they account. nil for an
	 * ordinary buffer, which is every buffer not made from a heap */
	DtvMetalHeap *_heap;
	NSUInteger _heapOffset, _heapSize;
	atomic_bool _aliasable;   /* -makeAliasable: the heap has that space back already */
	BOOL _askedPrivate;       /* made with MTLResourceStorageModePrivate (-storageMode) */
}
@property (readonly) struct rwa_buffer *mesaBuffer;
- (void)dtvAskedFor:(NSUInteger)options;
/* made from a heap: record the heap (retained), the offset and the accounted size */
- (void)dtvSetHeap:(DtvMetalHeap *)heap offset:(NSUInteger)offset size:(NSUInteger)size;
/* the bytes, for this driver: -contents is the program's */
- (void *)dtvContents;
- (unsigned)dtvChanges;
- (BOOL)dtvContentsGiven;
- (void)dtvLookAtCaller;
- (void)dtvWaitForGPU:(BOOL)write;
- (void)followCallerBytes:(const void *)bytes;
- (void)dtvCallerBytesModified;
- (void)dtvTakeCallerBytes;
- (void)dtvTakeCallerBytesForCommit:(unsigned)commit;
- (instancetype)initWithDevice:(DtvMetalDevice *)device
			length:(NSUInteger)length;
- (void *)contents;
@end

@interface DtvMetalDeallocNote : NSObject {
@public
	void (^_block)(void *, NSUInteger);
	void *_bytes;
	NSUInteger _length;
}
@end

/* Whether boot-arg KEY (e.g. "dtvmetal_skip=") names this draw: a comma-separated list of substrings of the
 * pipeline's "vertex/fragment" function names, each with an optional ":N" for its draws of more than N vertices. */
static BOOL
rw_draw_chosen(const char *key, const char *names, unsigned vertices)
{
	static struct { const char *key; char list[256]; } seen[4];
	const char *list = NULL;

	for (unsigned i = 0; i < 4; i++) {
		if (seen[i].key == key) {
			list = seen[i].list;
			break;
		}
		if (seen[i].key == NULL) {
			char args[1024] = "";
			size_t sz = sizeof(args) - 1;
			const char *at;

			if (dtv_boot_args(args, &sz) == 0 && (at = strstr(args, key)) != NULL) {
				at += strlen(key);
				memcpy(seen[i].list, at, MIN(strcspn(at, " "), sizeof(seen[i].list) - 1));
			}
			/* Note: HakiOS defaulted unset metal_skip= to "uber_vertex:4" for an Adreno 830
			 * hang; on DarwinTV unset dtvmetal_skip= skips nothing. */
			seen[i].key = key;
			list = seen[i].list;
			break;
		}
	}
	for (const char *name = list ?: ""; *name;) {
		size_t n = strcspn(name, ",");
		char want[96] = { 0 };
		unsigned most = ~0u;

		memcpy(want, name, MIN(n, sizeof(want) - 1));
		char *colon = strchr(want, ':');
		if (colon != NULL) {
			*colon = 0;
			most = (unsigned)strtoul(colon + 1, NULL, 10);
		}
		if (want[0] && strstr(names, want) != NULL && (most == ~0u || vertices > most)) {
			return YES;
		}
		name += n + (name[n] == ',');
	}
	return NO;
}

@implementation DtvMetalDeallocNote
- (void)dealloc
{
	if (_block != NULL) {
		_block(_bytes, _length);
		[_block release];
	}
	[super dealloc];
}
@end

/*
 * MTLLinkedFunctions registered against a stage's bytes for the library to translate in
 * (rwa_linked_register): `groups` name them as the stage's calls do, `functions` and
 * `privateFunctions` by their own names. Answers the functions in the order they were
 * registered, which is the order the library numbers them in for a visible function table
 * (nir_air.h, function_tables: a handle is one more than the place here), or nil.
 */
static NSData *rw_function_air(id function);

static NSArray *
rw_register_linked(id linked, NSData *stage_air, NSString *label)
{
	if (linked == nil || mesa.linked_register == NULL || stage_air == nil) {
		return nil;
	}
	NSMutableArray *fns = [NSMutableArray array], *names = [NSMutableArray array];
	for (id fn in ([linked respondsToSelector:@selector(functions)] ? [linked functions] : nil)) {
		[fns addObject:fn];
		[names addObject:[fn name] ?: @""];
	}
	for (id fn in ([linked respondsToSelector:@selector(privateFunctions)] ? [linked privateFunctions] : nil)) {
		[fns addObject:fn];
		[names addObject:[fn name] ?: @""];
	}
	NSDictionary *groups = [linked respondsToSelector:@selector(groups)] ? [linked groups] : nil;
	for (NSString *group in groups) {
		for (id fn in groups[group]) {
			[fns addObject:fn];
			[names addObject:group];
		}
	}
	struct rwa_linked_function list[8];
	NSData *keep[8];
	NSMutableArray *registered = [NSMutableArray array];
	unsigned count = 0;
	for (NSUInteger k = 0; k < [fns count] && count < 8; k++) {
		NSData *air = rw_function_air(fns[k]);
		if (air == nil) {
			continue;
		}
		keep[count] = air;
		list[count] = (struct rwa_linked_function){
			.name = strdup([names[k] UTF8String] ?: ""),
			.bitcode = [air bytes], .size = [air length],
			.entry = strdup([[fns[k] name] UTF8String] ?: ""),
		};
		rw_print("pipeline %s: links %s as %s (%lu bytes)\n", [label UTF8String] ?: "(no label)",
			 list[count].entry, list[count].name, (unsigned long)[air length]);
		[registered addObject:fns[k]];
		count++;
	}
	if (count > 0) {
		mesa.linked_register([stage_air bytes], [stage_air length], list, count);
	}
	for (unsigned i = 0; i < count; i++) {
		free((void *)list[i].name);
		free((void *)list[i].entry);
		keep[i] = nil;
	}
	return count > 0 ? registered : nil;
}

/*
 * The size and alignment a texture descriptor occupies in a heap's accounting: the one answer
 * -heapTextureSizeAndAlignWithDescriptor: gives and the heap accounts with, so an application
 * that sizes its heap with the device's answer is never refused over arithmetic it was not
 * told about. {0,0} when the pixel format is not one ctrace.h decodes (a depth or stencil
 * format, say): such a texture is refused from a heap by name, and the device's answer says
 * so with {0,0} rather than a number that would not be accounted.
 */
static MTLSizeAndAlign
rw_heap_size_and_align_for_texture(MTLTextureDescriptor *descriptor)
{
	uint64_t slices = [descriptor arrayLength];
	uint64_t type = [descriptor textureType];
	struct rw_heap_size_and_align r;

	if (slices == 0) {
		slices = 1;
	}
	if (type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray) {
		slices *= 6;
	}
	r = rw_heap_texture_size_and_align([descriptor width] != 0 ? [descriptor width] : 1,
					   [descriptor height] != 0 ? [descriptor height] : 1,
					   [descriptor depth] != 0 ? [descriptor depth] : 1,
					   slices,
					   [descriptor sampleCount] != 0 ? [descriptor sampleCount] : 1,
					   [descriptor mipmapLevelCount] != 0 ?
					   [descriptor mipmapLevelCount] : 1,
					   rw_ct_bytes_per_texel((unsigned)[descriptor pixelFormat]));
	return (MTLSizeAndAlign){ (NSUInteger)r.size, (NSUInteger)r.align };
}

/* Boot-arg dtvmetal_gpuout=1 (rw_outs says what it does): 0 off, 1 on, 2 on beside dtvgpu_import=2 or more, which has
 * the render targets drawn in place. With dtvgpu_import=1 alone they are not: its kernel half is all that is used. */
static int
rw_gpuout_mode(void)
{
	static int mode;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		if (dtv_boot_args(args, &size) != 0 ||
		    (at = strstr(args, "dtvmetal_gpuout=")) == NULL || (at != args && at[-1] != ' ') || at[16] != '1') {
			return;
		}
		BOOL there = mesa.texture_copy_out != NULL && mesa.finish != NULL;

		at = strstr(args, "dtvgpu_import=");
		mode = !there ? 0 : at != NULL && at[14] >= '2' && at[14] <= '9' ? 2 : 1;
		rw_print("dtvmetal_gpuout=1: %s\n", there ? "the GPU writes the surfaces back"
		                                          : "off, the compiler library is older");
	});
	return mode;
}

/* Boot-arg dtvmetal_ycbcr=1: WindowServer may draw into both planes of a Y'CbCr surface as one target (ycbcr_target.h). */
static bool
rw_ycbcr_mode(void)
{
	static bool on;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		on = dtv_boot_args(args, &size) == 0 &&
		     (at = strstr(args, "dtvmetal_ycbcr=")) != NULL && (at == args || at[-1] == ' ') && at[15] == '1';
	});
	return on;
}

static BOOL
rw_supports_ycbcr_formats_12(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	RW_ONCE("dtvmetal_ycbcr=1: the planes of a Y'CbCr surface may be one render target\n");
	return YES;
}

@implementation DtvMetalDevice

+ (void)load
{
	ensure_spi(self);
	if (rw_ycbcr_mode()) {
		/* what SkyLight asks before it makes such a target; without the argument, _MTLDevice's own answer, NO */
		(void)class_addMethod(self, sel_getUid("supportsYCBCRFormats12"), (IMP)rw_supports_ycbcr_formats_12, "B16@0:8");
	}
}

/* Whether a boot-arg that lists programs ("arg=name,name") names this one: 1 yes, 0 no, -1 no such argument. */
static int
rw_named_here(const char *arg)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *at, *me = getprogname();
	size_t n = strlen(me);

	if (dtv_boot_args(args, &size) != 0 ||
	    (at = strstr(args, arg)) == NULL) {
		return -1;
	}
	at += strlen(arg);
	if (*at == '"') {
		at++;
	}
	/* the names, separated by commas, up to the next space */
	while (*at != '\0' && *at != ' ' && *at != '"') {
		const char *end = at;

		while (*end != '\0' && *end != ',' && *end != ' ' && *end != '"') {
			end++;
		}
		if ((size_t)(end - at) == n && strncmp(at, me, n) == 0) {
			return 1;
		}
		at = *end == ',' ? end + 1 : end;
	}
	return 0;
}

/*
 * Boot-arg dtvmetal_procs="name name ...": the programs this device exists in; elsewhere Metal
 * finds no device, and a framework that has a way without one takes it. The window server's
 * compositor is what this driver serves well; RenderBox (SwiftUI's renderer) wants visible
 * function tables, vector function constants and framebuffer reads it does not have yet, and
 * the home screen came out black through it while its CPU path draws it whole. Unset: every
 * program.
 */
static BOOL
rw_metal_wanted_here(void)
{
	return rw_named_here("dtvmetal_procs=") != 0;
}

/*
 * Boot-arg dtvscreenprobe=N, a diagnosis of Q182 (no clock in the menu bar) and nothing else. MenuBarAgent keeps
 * a table of the displays whose key is -[NSScreen _UUIDString], and refuses every item of Control Center with
 * "Unknown Display ID" whatever identity the panel has. This plug-in is loaded in it, so it can say what AppKit
 * answers there, at 2, 10, 30 and 90 s: no screen, a screen without the string, or the right string. With N = 2 it
 * then sends AppKit's own "the screens changed" once, at 30 s: if the items come, the table was filled too early.
 */
static void
rw_screen_probe(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *at;

	if (strcmp(getprogname(), "MenuBarAgent") != 0 ||
	    dtv_boot_args(args, &size) != 0 ||
	    (at = strstr(args, "dtvscreenprobe=")) == NULL) {
		return;
	}
	BOOL tell = at[15] == '2';

	for (unsigned i = 0; i < 4; i++) {
		static const unsigned seconds[4] = { 2, 10, 30, 90 };
		unsigned after = seconds[i];

		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)after * (int64_t)NSEC_PER_SEC),
			       dispatch_get_main_queue(), ^{
			Class screenClass = NSClassFromString(@"NSScreen");
			SEL uuidOf = sel_registerName("_UUIDString"), idOf = sel_registerName("_displayID");
			NSArray *screens = screenClass == Nil ? nil :
			    ((id (*)(id, SEL))objc_msgSend)(screenClass, sel_registerName("screens"));

			rw_print("screen probe, %u s: %lu screen%s\n", after, (unsigned long)[screens count],
			         [screens count] == 1 ? "" : "s");
			for (id screen in screens) {
				NSString *uuid = [screen respondsToSelector:uuidOf] ?
				    ((id (*)(id, SEL))objc_msgSend)(screen, uuidOf) : nil;
				unsigned display = [screen respondsToSelector:idOf] ?
				    ((unsigned (*)(id, SEL))objc_msgSend)(screen, idOf) : 0;

				rw_print("screen probe, %u s: display %u, _UUIDString %s\n", after, display,
				         uuid != nil ? [uuid UTF8String] : "(nil)");
			}
			if (tell && after == 30) {
				rw_print("screen probe: NSApplicationDidChangeScreenParametersNotification sent\n");
				[[NSNotificationCenter defaultCenter]
				    postNotificationName:@"NSApplicationDidChangeScreenParametersNotification"
						  object:((id (*)(id, SEL))objc_msgSend)(NSClassFromString(@"NSApplication"),
							      sel_registerName("sharedApplication"))];
			}
		});
	}
}

- (instancetype)initWithAcceleratorPort:(io_service_t)port
{
	ensure_spi([self class]);

	if (!rw_metal_wanted_here()) {
		static dispatch_once_t probed;

		RW_ONCE("not a program named in dtvmetal_procs=: no Metal device here\n");
		dispatch_once(&probed, ^{ rw_screen_probe(); });
		/* not released: -[_MTLDevice dealloc] of a device its -init never ran on
		 * dispatch_release()s a NULL queue */
		return nil;
	}
	self = [super init];
	if (self == nil) {
		return nil;
	}
	_acceleratorService = port;
	if (port != IO_OBJECT_NULL) {
		IOObjectRetain(port);
	}

	/* Open the compiler/Gallium library if it is present. Its absence is not fatal:
	 * the device still exists and answers Metal's discovery queries, and refuses
	 * allocations/pipelines with a clear diagnostic when asked. */
	if (mesa_available()) {
		char why[256] = { 0 };

		_mesa = MESA(device_open, why, sizeof(why));
		rw_print("the compiler library %s\n",
		         _mesa != NULL ? MESA(device_name, _mesa) : why);
	}

	/* The struct Metal reads out of this device by raw pointer, filled here rather than on
	 * demand: the pointer is handed out without a lock, from whichever thread a renderer
	 * happens to be on, and here is the one moment when nobody can have asked yet. The
	 * name is Apple's own rule for a device that declines -- its -name with the spaces
	 * taken out (0x181a3ca0c) -- but the bytes are COPIED, which Apple's branch does not
	 * need to do: it keeps the autoreleased -UTF8String in a struct on its own stack and is
	 * done with it nine instructions later, while this one is answered to callers for as
	 * long as the device lives. See -targetDeviceInfo. */
	NSString *plain = [[self name] stringByReplacingOccurrencesOfString:@" "
								 withString:@""];
	const char *bytes = [plain UTF8String];

	snprintf(_targetName, sizeof(_targetName), "%s", bytes != NULL ? bytes : "");
	_target.target = 0;
	_target.version = 0;
	_target.name = _targetName;
	rw_print("targetDeviceInfo answers {0, 0, \"%s\"} -- _MTLDevice's own entry "
	         "answers NULL and Metal reads it without looking, so the precompiled pipelines "
	         "this device will be asked for are pipelines.%s\n", _target.name, _target.name);
	return self;
}

- (struct rwa_device *)mesaDevice
{
	return _mesa;
}

/*
 * The two SPI answers of macOS 13.5's Metal. -[MTLIOAccelService initWithAcceleratorPort:]
 * builds the device from the port, then sends it -_setAcceleratorService: with ITSELF, the
 * MTLIOAccelService object (an Objective-C object, not a port): retained here and released in
 * -dealloc, never handed to IOObjectRetain. Treating it as an io_service_t retained a pointer's
 * low 32 bits as a port name, and the Mach port guard killed WindowServer with
 * kGUARD_EXC_INVALID_NAME (m5-v22d). The port stays the one -initWithAcceleratorPort: got.
 */
- (void)_setAcceleratorService:(id)service
{
	id previous = _acceleratorServiceObject;

	_acceleratorServiceObject = [service retain];
	[previous release];
	rw_print("acceleratorService object %p set; the accelerator port is 0x%x\n",
	         (void *)service, (unsigned)_acceleratorService);
}

/* Not a stored copy of Apple's answer but the truth about this device: _MTLDevice answers 0,
 * which is "no accelerator", and a display then finds no device to draw through. */
- (io_service_t)acceleratorPort
{
	return _acceleratorService;
}

- (void)dealloc
{
	if (_mesa != NULL) {
		MESA_VOID(device_close, _mesa);
	}
	if (_acceleratorService != IO_OBJECT_NULL) {
		IOObjectRelease(_acceleratorService);
	}
	[_acceleratorServiceObject release];
	[super dealloc];
}

/*
 * The index -[_MTLDevice initLimits] and -initGPUFamilySupport switch on. HakiOS swept it on
 * iOS 16.5 (Metal 306.6.4): 0, 1 and 4 to 9 fill the limits table. On tvOS 16.6 (Metal 306.6.6)
 * profiles 0 and 1 abort in initLimits on `_limits.maxColorAttachments > 0`
 * (logs/qemu_20261208-g2b-a-discovery.log, -g2b-b-profile1.log): on tvOS the profile is not an
 * index from 0 but a tvOS feature set, and initLimits (Metal+0x78660) compares it with 30000,
 * 30001, 30002 and 30004 (MTLFeatureSet_tvOS_GPUFamily1_v1 to _v4). The default is 30004,
 * tvOS_GPUFamily1_v4, the newest set of the A8 of the Apple TV HD. The boot argument
 * dtvmetal_profile=N overrides it, so that each profile is measured rather than argued.
 *
 * macOS 13.5 is the same design over a DIFFERENT set, which is why the default is not shared
 * with the tvOS build. There, -[_MTLDevice initLimits] accepts 6, 7, 8, 9 (the iPhoneOS/Apple
 * families) and 10000, 10001, 10002 (macOS_GPUFamily1_v1 to _v3), and aborts on every other
 * value (read in macOS 13.5's Metal.framework for Q119, docs/open-questions.md). The tvOS
 * default 30004 is therefore not a wrong answer on macOS but a dead process: WindowServer waits
 * thirty seconds for a Metal device and aborts without one. So the macOS build answers 10000,
 * macOS_GPUFamily1_v1 -- the oldest macOS set, whose promises this driver keeps -- and
 * dtvmetal_profile=N still overrides it for measurement.
 */
/*
 * QuartzCore of tvOS 16.6 asks -supportsTileShaders when it makes its Metal context and keeps the
 * answer as bit 22 of the flags at 0xa2c of the context (QuartzCore+0x14d2e8); with it set it
 * builds its tile pipelines (newRenderPipelineStateWithTileDescriptor:, QuartzCore+0x13c8c4) and
 * aborts on "Metal failed to build render pipeline" when they do not build. _MTLDevice answers
 * yes from its own tables for the feature set this device claims; this driver has no tile
 * shading (every tile binding is refused, -dtvNoTileShading), so the truthful answer is no
 * (logs/qemu_20261208-g2b-h-backboardd.log).
 */
/*
 * Whether an image may be sampled where the program left it, without a texture that owns its memory. _MTLDevice says yes
 * for a class that does not answer, and Apple's says no (an M4's, macOS 27.0.1). QuartzCore, told yes, asks for a texture
 * of all its mipmap levels over the pixels of the first (-newTiledTextureWithBytesNoCopy:...), and for nothing that would
 * make the others: every picture drawn at less than its size was what the memory had held before, noise or nothing (some
 * of Spotlight's icons, Q191). Told no, it copies the picture in and has the levels made (-generateMipmapsForTexture:).
 */
- (BOOL)supportsBufferlessClientStorageTexture { return NO; }

- (BOOL)supportsTileShaders
{
	RW_ONCE("supportsTileShaders: no (no tile shading here)\n");
	return NO;
}

/*
 * Boot-arg dtvmetal_apple2=name,name: the programs told yes when they ask for MTLGPUFamilyApple2, and for Apple1, which
 * every Apple2 GPU is. The truthful answer is no (below), and a program that asks so as to use what the family promises
 * must hear it. So the yes is given by name, to programs whose use of it has been read and is served. Unset: nobody.
 *
 * Apple's Chess (27.2.1) draws with Metal when Apple2 is yes and with OpenGL when it is no. What it takes of the family is
 * one thing: the reflection of its pieces is blurred by MetalPerformanceShaders into a BGRA8Unorm_sRGB texture, and a
 * kernel may write that format from Apple2 on (libdtv-air encodes it in the shader). MetalPerformanceShaders stops the
 * program if the format cannot be written, and Metal's table of formats (MTLPixelFormatGetInfoForDevice) asks Apple1
 * first: with no there, it reads the table of an old Mac, whatever is said of Apple2.
 */
static BOOL
rw_apple2_said_here(void)
{
	static dispatch_once_t once;
	static BOOL said;

	dispatch_once(&once, ^{ said = rw_named_here("dtvmetal_apple2=") == 1; });
	return said;
}

/*
 * Boot-arg dtvmetal_apple5=name,name: the programs told yes for MTLGPUFamilyApple1 to Apple5. macOS's OpenGL over Metal
 * (AppleMetalOpenGLRenderer, which CGL loads when the accelerator names it, dtvgl=1) takes a device that is not an AMD,
 * NVIDIA or Intel one only if it answers yes to Apple7 or Apple5, and stops the program otherwise ("Unknown GPU!!",
 * GLDDeviceRec::initWithDisplayMask, m27-hw-81). Said by name, like Apple2 above, to programs that use OpenGL. Unset:
 * nobody.
 */
static BOOL
rw_apple5_said_here(void)
{
	static dispatch_once_t once;
	static BOOL said;

	dispatch_once(&once, ^{ said = rw_named_here("dtvmetal_apple5=") == 1; });
	return said;
}

/*
 * Boot-arg dtvmetal_mac2=name,name: the programs told yes for MTLGPUFamilyMac2 (2002). ANGLE, which draws WebGL in
 * WebKit's GPU process, takes the Metal backend on macOS only from a device that answers yes to Mac2
 * (IsMetalRendererAvailable); with no there the context is lost at creation and our device is asked nothing more
 * (m27-hw-83, m27-hw-84: 2001 yes, 2002 no). Said by name, to the programs that need it. Unset: nobody.
 */
static BOOL
rw_mac2_said_here(void)
{
	static dispatch_once_t once;
	static BOOL said;

	dispatch_once(&once, ^{ said = rw_named_here("dtvmetal_mac2=") == 1; });
	return said;
}

/*
 * Boot-arg dtvmetal_auto=N, the sum of answers.h's bits: the answers follow the image that asks instead of the lists of
 * programs. A list that is on the boot line wins over its rule. Unset or 0: no rule.
 */
static unsigned
rw_rules(void)
{
	static dispatch_once_t once;
	static unsigned rules;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		if (dtv_boot_args(args, &size) == 0 &&
		    (at = strstr(args, "dtvmetal_auto=")) != NULL && (at == args || at[-1] == ' ')) {
			rules = rw_auto_rules((unsigned)strtoul(at + strlen("dtvmetal_auto="), NULL, 10),
			    (rw_named_here("dtvmetal_apple5=") >= 0 ? RW_AUTO_OPENGL : 0) |
			    (rw_named_here("dtvmetal_mac2=") >= 0 ? RW_AUTO_MAC2 : 0) |
			    (rw_named_here("dtvmetal_ci=") >= 0 ? RW_AUTO_CORE_IMAGE : 0) |
			    (rw_named_here("dtvmetal_apple2=") >= 0 ? RW_AUTO_APPLE2 : 0));
		}
	});
	return rules;
}

/*
 * Whether a rule says yes to the code at this return address. Metal's table of formats asks a dozen families per
 * question, so the image of an address is looked for once: a slot holds the address and, above it, the image's kind.
 */
static BOOL
rw_rule_says_yes(const void *caller, NSInteger family)
{
	static _Atomic uint64_t seen[64];
	static _Atomic bool apple2;
	uint64_t at = (uint64_t)(uintptr_t)ptrauth_strip(caller, ptrauth_key_return_address);
	_Atomic uint64_t *slot = &seen[(at >> 2) % 64];
	uint64_t known;
	enum rw_image image;

	if ((rw_rules() & (RW_AUTO_OPENGL | RW_AUTO_MAC2 | RW_AUTO_APPLE2)) == 0) {
		return NO;
	}
	known = atomic_load(slot);
	if ((known & 0xffffffffffffffull) != at) {
		Dl_info info = { 0 };

		known = at | (uint64_t)rw_image_of(dladdr((const void *)(uintptr_t)at, &info) != 0 ?
		                                       info.dli_fname : NULL) << 56;
		atomic_store(slot, known);
	}
	image = (enum rw_image)(known >> 56);
	if (!rw_auto_yes(rw_rules(), image, atomic_load(&apple2), family)) {
		return NO;
	}
	if (image == RW_IMAGE_SYSTEM_APP && family == 1002) {
		atomic_store(&apple2, true);
	}
	RW_ONCE("dtvmetal_auto=: family %ld, yes to %s\n", (long)family,
	        image == RW_IMAGE_OPENGL ? "OpenGL's renderer" : image == RW_IMAGE_ANGLE ? "ANGLE" :
	        "a system application");
	return YES;
}

/*
 * QuartzCore of tvOS 16.6 asks -supportsFamily: MTLGPUFamilyApple2 (1002) four times when it makes
 * its Metal context (QuartzCore+0x14d05c to +0x14d0d4) and keeps the answers as bits 1, 4, 9 and 10
 * of the flags at 0xa2c. Bit 9 is its reading of the extended-range formats: its table from an
 * IOSurface's pixel format to a Metal one gives 'w30r' MTLPixelFormatBGR10_XR (554) with that bit
 * and nothing without it (+0x13bdb8), and it views a 'b3a8' or '&b38' surface as 554 with it
 * (+0x139ab4). _MTLDevice answers yes from the tables of the feature set this device has to claim
 * (tvOS_GPUFamily1_v4, the A8, -featureProfile above), and backboardd then aborts on a pipeline
 * whose colour attachment is 554 (logs/qemu_20261208-g2b-j-fmt550.log). Gallium has no
 * extended-range format and this driver has none either. A family promises all of its features,
 * so the truthful answer is no for Apple2 and every later Apple family; the others (Apple1, the
 * Mac, Common and Metal3 families) stay _MTLDevice's own.
 */
- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily
{
	static uint32_t said;
	/* the families the switch below does not know, each said ONCE, and only the first 16
	 * different values remembered -- CoreAnimation asks for family 0 several times a frame
	 * (4,700 lines in ten minutes over a 115200-baud console), and past sixteen distinct
	 * unknown values nothing more is said at all. The answer given never changes. */
	static NSInteger unknown[16];
	static unsigned unknown_count;
	BOOL answer;
	NSInteger family = (NSInteger)gpuFamily;

	if (rw_rule_says_yes(__builtin_return_address(0), family)) {
		return YES;
	}
	if ((family == 1001 || family == 1002) && rw_apple2_said_here()) {
		answer = YES;
	} else if (family >= 1001 && family <= 1005 && rw_apple5_said_here()) {
		answer = YES;
	} else if (family >= 1002 && family <= 1009) {
		answer = NO;
	} else if (family == 2002 && rw_mac2_said_here()) {
		answer = YES;
	} else {
		answer = [super supportsFamily:gpuFamily];
	}
	/* one line per family asked, the first time it is asked (bits: Apple 1-9, Mac 1-2,
	 * Common 1-3, Metal3) */
	{
		int bit = -1;

		if (family >= 1001 && family <= 1009) {
			bit = (int)(family - 1001);
		} else if (family >= 2001 && family <= 2002) {
			bit = 9 + (int)(family - 2001);
		} else if (family >= 3001 && family <= 3003) {
			bit = 11 + (int)(family - 3001);
		} else if (family == 5001) {
			bit = 14;
		}
		if (bit >= 0) {
			if (said & (1u << bit)) {
				return answer;
			}
			said |= 1u << bit;
		} else {
			unsigned i;

			for (i = 0; i < unknown_count; i++) {
				if (unknown[i] == family) {
					return answer;
				}
			}
			if (unknown_count >= sizeof(unknown) / sizeof(unknown[0])) {
				return answer;
			}
			unknown[unknown_count++] = family;
		}
		rw_print("supportsFamily %ld: %s%s\n", (long)family, answer ? "yes" : "no",
		         family < 1001 || family > 1009 || (family == 1001 && !answer) ? "" : answer ?
		             " (dtvmetal_apple2= or dtvmetal_apple5= names this program; there is still no tile shading)" :
		             " (no extended-range formats, no tile shading: not an Apple2 GPU)");
	}
	return answer;
}

- (NSUInteger)featureProfile
{
	static NSUInteger profile = (NSUInteger)-1;

	if (profile == (NSUInteger)-1) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

#if TARGET_OS_OSX
		/* macOS 13.5's initLimits takes 6-9 and 10000-10002 only; see the comment above. */
		profile = 10000;
#else
		profile = 30004;
#endif
		if (dtv_boot_args(args, &size) == 0 &&
		    (at = strstr(args, "dtvmetal_profile=")) != NULL && (at == args || at[-1] == ' ')) {
			profile = (NSUInteger)strtoul(at + strlen("dtvmetal_profile="), NULL, 10);
		}
		rw_print("featureProfile %lu (override with dtvmetal_profile=N)\n",
		         (unsigned long)profile);
	}
	return profile;
}

/* A placeholder, and named as one: nothing has yet measured what the kernel's gemNew will
 * give in one allocation. It only has to be non-zero for initLimits to accept it. */
- (uint64_t)maxBufferLength
{
	return 256ULL << 20;
}

static NSData *rw_function_air(id function);

/* GLCoreIR (glcoreir.m): macOS's OpenGL over Metal -- AppleMetalOpenGLRenderer, used when
 * dtvgl=1 names this accelerator -- makes its functions with
 * -newFunctionWithGLCoreIR:inputsDescription:functionType:, and their bitcodeData is a
 * GLCoreIR blob rather than LLVM bitcode (the 76-byte record beginning 02 00 00 00
 * 10 00 00 00 is the fixed-function fragment state, tag 2), so the translator refused the
 * pipeline and GL cleared but drew nothing. The blob is converted with Apple's own
 * converter here and the pipeline carries on with the AIR exactly as for any other
 * function. Only a GLCoreIR blob reaches the converter -- a blob that is already bitcode
 * is returned unchanged -- so no non-GL program's behaviour changes. The converter's
 * plugin return data is kept on the pipeline (rw_key_glcoreir) for the reflection object
 * AppleMetalOpenGLRenderer reads it back out of. */
static char rw_key_glcoreir;

/* The arguments of one of a pipeline's functions, for the reflection. */
static NSArray *
rw_render_arguments(const struct rwa_render *render, int fragment)
{
	NSMutableArray *all = [NSMutableArray array];
	struct rwa_argument a;

	for (unsigned i = 0; mesa.render_argument != NULL && mesa.render_argument(render, fragment, i, &a); i++) {
		if (a.index != ~0u) {
			[all addObject:[[[DtvGLArgument alloc] initWithName:a.name type:a.type index:a.index
								       size:a.size active:a.active != 0]
					   autorelease]];
		}
	}
	return all;
}

static NSData *
rw_glcoreir_air(id function, NSData *air, BOOL fragment, id descriptor, NSData **pluginReturn,
		char *why, size_t whylen)
{
	static SEL bitcode_type;
	uint32_t tag;
	BOOL glcoreir, stripped = NO;
	NSData *payload, *converted;
	uint64_t t0, ms;
	mach_timebase_info_data_t tb;

	if (why != NULL && whylen > 0)
		why[0] = '\0';
	if (air == nil)
		return air;
	if (bitcode_type == NULL)
		bitcode_type = sel_getUid("bitcodeType");
	tag = dtv_glcoreir_tag(air);
	glcoreir = tag >= 1u && tag <= 4u;
	if (!glcoreir && tag != 0u && tag != 0x0B17C0DEu && function != nil &&
	    [function respondsToSelector:bitcode_type] &&
	    ((NSUInteger (*)(id, SEL))objc_msgSend)(function, bitcode_type) == 1)
		glcoreir = YES;   /* not bitcode, and the function says it came from GLCoreIR */
	if (!glcoreir)
		return air;
	payload = dtv_glcoreir_payload(air, &stripped);
	t0 = mach_absolute_time();
	converted = dtv_glcoreir_to_air(payload, fragment,
	    fragment ? dtv_glcoreir_fragment_plugin_data(descriptor) : nil, pluginReturn,
	    why, whylen);
	mach_timebase_info(&tb);
	ms = (mach_absolute_time() - t0) * tb.numer / tb.denom / 1000000ull;
	{
		static unsigned said;

		if (++said <= 8 || said % 32 == 0) {
			if (converted != nil) {
				rw_print("glcoreir: %s stage, tag %u, %lu bytes%s -> %lu bytes of AIR in %llu ms\n",
					 fragment ? "fragment" : "vertex", tag,
					 (unsigned long)[air length],
					 stripped ? " (Apple's u32 length stripped)" : "",
					 (unsigned long)[converted length], ms);
				/* where the renderer is to bind the uniforms, among others */
				id told = *pluginReturn == nil ? nil : [NSPropertyListSerialization
				    propertyListWithData:*pluginReturn options:0 format:NULL error:NULL];

				rw_print("glcoreir: it returns %s\n", [[[[told description]
				    componentsSeparatedByCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]]
				    componentsJoinedByString:@""] UTF8String] ?: "nothing");
			} else
				rw_print("glcoreir: %s stage, tag %u, %lu bytes NOT converted: %s\n",
					 fragment ? "fragment" : "vertex", tag,
					 (unsigned long)[air length], why);
		}
	}
	return converted;
}

/* A Y'CbCr target has no alpha, and an Apple GPU blends with 1 for it, whatever was drawn or cleared; the picture that
 * stands for it has one, which no factor must read. */
static void
rw_blend_without_alpha(struct rwa_color_blend *blend)
{
	unsigned *factors[] = { &blend->source_rgb_blend_factor, &blend->destination_rgb_blend_factor };

	for (unsigned i = 0; i < 2; i++) {
		if (*factors[i] == MTLBlendFactorDestinationAlpha) {
			*factors[i] = MTLBlendFactorOne;
		} else if (*factors[i] == MTLBlendFactorOneMinusDestinationAlpha ||
		           *factors[i] == MTLBlendFactorSourceAlphaSaturated) {
			*factors[i] = MTLBlendFactorZero;
		}
	}
}

/* A pipeline of a fragment shader of this driver's own, over the whole of an attachment (DtvYCbCrDevice). */
- (id)dtvOwnPipeline:(const void *)air length:(size_t)length entry:(const char *)entry format:(unsigned)format
{
	struct rwa_render_shape shape = { .sample_count = 1, .color_count = 1, .color_blend_count = 8 };
	struct rwa_render_info info = { 0 };
	struct rwa_render *render;
	char why[512] = "there is no compiler library";

	shape.color_format[0] = format;
	for (unsigned i = 0; i < 8; i++) {
		shape.color_blend[i].write_mask = 0xf;
	}
	if (_mesa == NULL || mesa.render_create == NULL) {
		render = NULL;
	} else if (mesa.set_pipe_lock != NULL) {
		render = mesa.render_create(_mesa, NULL, 0, NULL, air, length, entry, &shape, &info, why, sizeof(why));
	} else {
		render = MESA(render_create, _mesa, NULL, 0, NULL, air, length, entry, &shape, &info, why, sizeof(why));
	}
	if (render == NULL) {
		RW_AGAIN("%s is refused: %s\n", entry, why);
		return nil;
	}
	MTLRenderPipelineDescriptor *descriptor = [[MTLRenderPipelineDescriptor alloc] init];

	[descriptor setLabel:[NSString stringWithUTF8String:entry]];
	[[[descriptor colorAttachments] objectAtIndexedSubscript:0] setPixelFormat:(MTLPixelFormat)format];
	id made = [[DtvMetalRenderPipeline alloc] initWithDtvDevice:self render:render info:&info descriptor:descriptor];

	[descriptor release];
	return made;
}

/*
 * The render pipeline, by the same rule as the compute one: both of _MTLDevice's entry points
 * go through its nil -compiler, so a driver that leaves them alone gets nil and no reason.
 *
 * One asymmetry is deliberate and is the measured road rather than a shortcut. When the
 * descriptor names no vertex function, the compiler library supplies a pass-through vertex
 * stage over the whole attachment -- which is exactly how air_run has drawn every fragment
 * shader of the corpus, 255 of them compared pixel by pixel (docs/air.md). A descriptor that
 * does name one passes both modules and nothing is generated.
 */
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
				     error:(NSError **)error
{
	static SEL bitcode;

	if (bitcode == NULL) {
		bitcode = sel_getUid("bitcodeData");
	}
	if (descriptor == nil) {
		return [self fail:error with:@"no render pipeline descriptor"];
	}
	if (_mesa == NULL) {
		return [self fail:error with:@"there is no GPU compiler here: libdtv-air.dylib "
					     @"is missing, could not open a device, or is older "
					     @"than this driver"];
	}
	if (mesa.render_create == NULL) {
		/* The order of these two matters: the first version asked about render_create
		 * first and would have told a caller that a library which never loaded "can
		 * compute but not yet draw", which is a sentence about a library that is not
		 * there. */
		return [self fail:error with:@"this compiler library can compute but not yet "
					     @"draw"];
	}

	id vertex = [descriptor vertexFunction];
	id fragment = [descriptor fragmentFunction];

	/* A pipeline with no fragment function: Metal accepts it, and nothing is written to the
	 * colour (Mesa's v3dv adds a no-op fragment shader for the same case, v3dv_pipeline.c).
	 * Gallium wants a fragment shader, so it gets one that does nothing (rw_depth.metal).
	 * With no colour attachment the pass draws depth alone -- a shadow map (Chess) -- and
	 * keeps the path it has had; with one, it is built with the colour write masks off and
	 * blending off (below), so the attachment is drawn into and nothing lands in it. */
	BOOL depth_alone = fragment == nil && vertex != nil;
	for (NSUInteger i = 0; depth_alone && i < 8; i++) {
		depth_alone = (NSUInteger)[[[descriptor colorAttachments] objectAtIndexedSubscript:i] pixelFormat] == 0;
	}
	if (fragment == nil && vertex == nil) {
		return [self fail:error with:@"the descriptor names no vertex function and no fragment "
					     @"function"];
	}
	/* a colour attachment and no fragment function to write it: nothing is written to it */
	BOOL colour_unwritten = fragment == nil && !depth_alone;
	if ((fragment != nil && ![fragment respondsToSelector:bitcode]) ||
	    (vertex != nil && ![vertex respondsToSelector:bitcode])) {
		return [self fail:error with:@"a function in this descriptor does not answer "
					     @"bitcodeData, so its AIR cannot be read"];
	}
	NSData *fragment_air = fragment == nil ?
	    [NSData dataWithBytesNoCopy:(void *)rw_depth_air length:rw_depth_air_len freeWhenDone:NO] : rw_function_air(fragment);
	const char *fragment_entry = fragment == nil ? "rw_depth_fragment" : [[fragment name] UTF8String];
	if (fragment != nil && rw_generic_mode() == 2 &&
	    rw_is_generic(objc_getAssociatedObject(fragment, &rw_key_base), objc_getAssociatedObject(fragment, &rw_key_values))) {
		static unsigned stood_in;
		if (++stood_in <= 4 || stood_in % 50 == 0) {
			rw_print("pipeline %s: %s is the generic uber shader; drawn with the stand-in that draws nothing "
			         "(%u so far, boot-arg dtvmetal_generic)\n", [[descriptor label] UTF8String] ?: "(no label)",
			         fragment_entry, stood_in);
		}
		fragment_air = [NSData dataWithBytesNoCopy:(void *)rw_null_air length:rw_null_air_len freeWhenDone:NO];
		fragment_entry = "rw_null_fragment";
	}
	NSData *vertex_air = vertex != nil ? rw_function_air(vertex) : nil;

	/* GLCoreIR: convert a GL blob to AIR before the translator sees it
	 * (rw_glcoreir_air above); the converter's plugin return data rides along for the
	 * reflection answer. A blob that is already bitcode comes back unchanged. */
	NSData *gl_vertex_return = nil, *gl_fragment_return = nil;
	{
		char glwhy[256];
		NSData *converted;

		glwhy[0] = '\0';
		converted = rw_glcoreir_air(fragment, fragment_air, YES, descriptor,
		    &gl_fragment_return, glwhy, sizeof(glwhy));
		if (converted != nil)
			fragment_air = converted;
		else if (glwhy[0] != '\0')
			return [self fail:error with:[NSString stringWithUTF8String:glwhy]];
		glwhy[0] = '\0';
		converted = rw_glcoreir_air(vertex, vertex_air, NO, descriptor,
		    &gl_vertex_return, glwhy, sizeof(glwhy));
		if (converted != nil)
			vertex_air = converted;
		else if (glwhy[0] != '\0')
			return [self fail:error with:[NSString stringWithUTF8String:glwhy]];
	}

	if (fragment_air == nil || [fragment_air length] == 0) {
		return [self fail:error with:@"the fragment function has no bitcode"];
	}

	/* MTLLinkedFunctions: the functions a stage calls through NAME.MTL_VISIBLE_FN_REF (RenderBox's
	 * custom effects -- SwiftUI shaders such as MercuryPoster's wallpaper -- as custom_fn), registered
	 * against the fragment's bytes for the library to translate in (rw_register_linked) */
	NSArray *fragmentLinked = nil;
	if ([descriptor respondsToSelector:@selector(fragmentLinkedFunctions)]) {
		fragmentLinked = rw_register_linked([descriptor fragmentLinkedFunctions], fragment_air,
						    [descriptor label]);
	}

	struct rwa_render_shape shape = { .sample_count = (unsigned)[descriptor rasterSampleCount] };

	/*
	 * THE COLOUR ATTACHMENTS, each one's format AND ITS BLEND STATE.
	 *
	 * The blend half is what the home screen was missing: with no blend state in the
	 * contract the library made every pipeline opaque, and CoreAnimation composites with
	 * PREMULTIPLIED ALPHA -- so a label layer whose background is transparent black was
	 * drawn as opaque black, which is the black box behind every icon name in the
	 * photographs.
	 *
	 * All eight are read, as the formats are, and for the same reason: Apple's array
	 * answers -objectAtIndexedSubscript: for every index in range and an attachment an
	 * application never touched holds Apple's own defaults -- blendingEnabled NO,
	 * writeMask All, the factors One and Zero, both operations Add (MTLRenderPipeline.h).
	 * Nothing is interpreted here. Every number goes across as Metal's own and the
	 * library maps the three enumerations by table, because a cast between them is wrong:
	 * MTLBlendFactor and pipe_blendfactor agree on two of nineteen values and
	 * MTLColorWriteMask's bits run in the opposite order to Gallium's colormask.
	 *
	 * `color_blend_count` is set to eight -- all eight entries filled in -- and NOT to
	 * the attachment count: a zero there means "this shape carries no blend state at
	 * all", which is the old opaque behaviour, and that is a thing this driver must never
	 * say by accident.
	 */
	for (unsigned i = 0; i < 8; i++) {
		MTLRenderPipelineColorAttachmentDescriptor *attachment =
		    [[descriptor colorAttachments] objectAtIndexedSubscript:i];
		unsigned format = attachment != nil ? (unsigned)[attachment pixelFormat] : 0;
		bool planes = rw_ycbcr_mode() && dtv_ycbcr_format(format) != NULL;

		if (planes) {
			format = DTV_YCBCR_PICTURE;   /* what such a target is drawn in */
		}
		shape.color_format[i] = format;
		if (format != 0) {
			shape.color_count = i + 1;
		}
		if (attachment == nil) {
			/* an array that answered nil has no defaults to pass on, so this
			 * entry says what Metal's own untouched descriptor says: no
			 * blending, every channel written */
			shape.color_blend[i].write_mask = 0xf;   /* MTLColorWriteMaskAll */
			continue;
		}
		shape.color_blend[i].blending_enabled =
		    [attachment isBlendingEnabled] ? 1 : 0;
		shape.color_blend[i].rgb_blend_operation =
		    (unsigned)[attachment rgbBlendOperation];
		shape.color_blend[i].alpha_blend_operation =
		    (unsigned)[attachment alphaBlendOperation];
		shape.color_blend[i].source_rgb_blend_factor =
		    (unsigned)[attachment sourceRGBBlendFactor];
		shape.color_blend[i].destination_rgb_blend_factor =
		    (unsigned)[attachment destinationRGBBlendFactor];
		shape.color_blend[i].source_alpha_blend_factor =
		    (unsigned)[attachment sourceAlphaBlendFactor];
		shape.color_blend[i].destination_alpha_blend_factor =
		    (unsigned)[attachment destinationAlphaBlendFactor];
		shape.color_blend[i].write_mask = (unsigned)[attachment writeMask];
		if (planes) {
			rw_blend_without_alpha(&shape.color_blend[i]);
		}
	}
	if (colour_unwritten) {
		/* No fragment function writes the colour: every mask off and blending with
		 * them, so the attachment is drawn into and nothing lands in it. This is
		 * what Metal does with such a pipeline, and what the fixed function is
		 * left doing behind v3dv's no-op fragment shader. */
		for (unsigned i = 0; i < 8; i++) {
			shape.color_blend[i].write_mask = 0;   /* MTLColorWriteMaskNone */
			shape.color_blend[i].blending_enabled = 0;
		}
	}
	shape.color_blend_count = 8;
	/*
	 * And the measurement this was built to make: what the window server actually asks
	 * for, one line per attachment it has, printed BEFORE the library can refuse any of
	 * it. These are Metal's own numbers, so `blend 1 rgb 1/5 op 0 alpha 1/5 op 0` is
	 * premultiplied source-over (One, OneMinusSourceAlpha, Add) and `blend 1 rgb 4/5` is
	 * straight alpha instead -- the one distinction a boot log has to be able to make.
	 *
	 * THE LABEL IS HERE BECAUSE IT IS THE ANSWER. CoreAnimation builds a pipeline's
	 * label out of the specification it compiled: `encode_segment` emits a `B<mnemonic>`
	 * segment IF AND ONLY IF the fixed-function blend mode is not its "none" value
	 * (0x36), so `com.apple.coreanimation.draw.PBGRABsovXm_...` is a pipeline whose
	 * blending this descriptor carries and `com.apple.coreanimation.draw.PBGRAXm_...` is
	 * one that blends INSIDE ITS FRAGMENT SHADER and leaves this descriptor at Apple's
	 * defaults. One grep over a boot log then says which of the two the home screen is
	 * made of, which no amount of reading the enumerations can.
	 */
	bool blend_is_new = false;

	for (unsigned i = 0; i < shape.color_count; i++) {
		blend_is_new |= rw_blend_line(i, shape.color_format[i],
		                              &shape.color_blend[i]);
	}
	/* and the label, on a pipeline whose blend configuration has not been seen before:
	 * one per distinct configuration is the whole of what the label has to say, and the
	 * compositor has over a hundred of them per boot */
	if (blend_is_new) {
		NSString *label = [descriptor label];

		rw_print("blend: ... and the first such pipeline's label is %s\n",
		         label != nil ? [label UTF8String] : "(none)");
	}
	/* Both aspect formats, as Metal's descriptor has them, and the library requires
	 * them to name one texture: an application with a combined format sets the same
	 * MTLPixelFormat on both, because there is one attachment behind the two
	 * properties. Passing them through separately rather than folding them here is
	 * what lets the library refuse a descriptor that names two different formats by
	 * name instead of this driver picking one of them. */
	shape.depth_format = (unsigned)[descriptor depthAttachmentPixelFormat];
	shape.stencil_format = (unsigned)[descriptor stencilAttachmentPixelFormat];

	/*
	 * THE VERTEX DESCRIPTOR, which is what the window server asked this driver for and
	 * did not get: one pipeline specification was refused 80 times with "reads vertex
	 * attributes ([[stage_in]]), and this contract carries no vertex attribute layout"
	 * (docs/metal.md 10.44, 10.45), because the layout lives here and nowhere in the AIR.
	 *
	 * Both of Metal's arrays are read whole, index by index, and passed through as
	 * Metal's own numbers -- the library decides what it can honour and refuses the
	 * rest BY NAME, which is the half this driver must not do for it: a format a6xx
	 * cannot fetch and an offset past twelve bits are both things freedreno would take
	 * silently (air_metal.h has the register fields).
	 *
	 * There is no count to read on either side. Apple's arrays answer
	 * -objectAtIndexedSubscript: for every index in range and a descriptor an
	 * application never touched holds MTLVertexFormatInvalid in every attribute, which
	 * is what the library reads as "not configured" -- so the loop is the whole array
	 * and the formats decide. The range is Apple's 31 of each, from the feature tables,
	 * and asking past it would raise.
	 */
	MTLVertexDescriptor *vd = [descriptor vertexDescriptor];

	if (vd != nil) {
		unsigned configured = 0, highest = 0;

		for (unsigned i = 0; i < RWA_MAX_VERTEX_ATTRIBUTES; i++) {
			MTLVertexAttributeDescriptor *a =
			    [[vd attributes] objectAtIndexedSubscript:i];
			unsigned format = a != nil ? (unsigned)[a format] : 0;

			if (format == 0) {
				continue;
			}
			shape.vertex_attribute[i].format = format;
			shape.vertex_attribute[i].offset = (unsigned)[a offset];
			shape.vertex_attribute[i].buffer_index = (unsigned)[a bufferIndex];
			configured++;
			if ((unsigned)[a bufferIndex] > highest) {
				highest = (unsigned)[a bufferIndex];
			}
		}
		for (unsigned k = 0; k < RWA_MAX_VERTEX_BUFFERS; k++) {
			MTLVertexBufferLayoutDescriptor *l =
			    [[vd layouts] objectAtIndexedSubscript:k];

			if (l == nil) {
				continue;
			}
			shape.vertex_layout[k].stride = (unsigned)[l stride];
			shape.vertex_layout[k].step_function = (unsigned)[l stepFunction];
			shape.vertex_layout[k].step_rate = (unsigned)[l stepRate];
		}
		if (configured > 0) {
			/* the layout itself, once for every different one: which format at which
			 * offset of which buffer, and each buffer's stride -- what a picture whose
			 * vertex colours come out wrong has to be checked against */
			static NSMutableSet *seen;
			NSMutableString *what = [NSMutableString stringWithFormat:@"%s:",
			    vertex != nil ? [[vertex name] UTF8String] : "-"];

			for (unsigned i = 0; i < RWA_MAX_VERTEX_ATTRIBUTES; i++) {
				if (shape.vertex_attribute[i].format != 0) {
					[what appendFormat:@" a%u=fmt%u@%u/b%u", i, shape.vertex_attribute[i].format,
					    shape.vertex_attribute[i].offset, shape.vertex_attribute[i].buffer_index];
				}
			}
			for (unsigned k = 0; k < RWA_MAX_VERTEX_BUFFERS; k++) {
				if (shape.vertex_layout[k].stride != 0) {
					[what appendFormat:@" b%u stride %u step %u", k, shape.vertex_layout[k].stride,
					    shape.vertex_layout[k].step_function];
				}
			}
			@synchronized ([DtvMetalDevice class]) {
				if (seen == nil) {
					seen = [NSMutableSet new];
				}
				if (![seen containsObject:what]) {
					[seen addObject:what];
					rw_print("vertex layout %s\n", what.UTF8String);
				}
			}
		}
	}

	/* Which functions each of CoreAnimation's pipelines is made of, once per label: its labels name the
	 * uber shader's configuration (PBGRABsovXm_TvrbA2Xhfn_... is a variable blur), and whether that is a
	 * specialised fixed_frag, an unspecialised one, or one of the plain shaders decides what it draws. */
	{
		static NSMutableSet *named;
		NSString *label = [descriptor label] ?: @"(no label)";
		BOOL first = NO;
		@synchronized ([DtvMetalDevice class]) {
			if (named == nil) {
				named = [NSMutableSet new];
			}
			if (![named containsObject:label] && [named count] < 400) {
				[named addObject:label];
				first = YES;
			}
		}
		if (first) {
			rw_print("pipeline %s: %s + %s%s\n", label.UTF8String,
			         vertex != nil ? [[vertex name] UTF8String] : "(generated)", [[fragment name] UTF8String],
			         objc_getAssociatedObject(fragment, &rw_key_values) != nil ? " (specialised)" : "");
		}
	}

	char why[512] = { 0 };
	struct rwa_render_info info = { 0 };
	uint64_t t0 = mach_absolute_time();
	struct rwa_render *render;
	if (mesa.set_pipe_lock != NULL) {
		/* the library takes the lock itself, around the part that uses the context */
		render = mesa.render_create(_mesa,
		    vertex_air != nil ? [vertex_air bytes] : NULL,
		    vertex_air != nil ? [vertex_air length] : 0,
		    vertex != nil ? [[vertex name] UTF8String] : NULL,
		    [fragment_air bytes], [fragment_air length], fragment_entry,
		    &shape, &info, why, sizeof(why));
	} else {
		render = MESA(render_create, _mesa,
		    vertex_air != nil ? [vertex_air bytes] : NULL,
		    vertex_air != nil ? [vertex_air length] : 0,
		    vertex != nil ? [[vertex name] UTF8String] : NULL,
		    [fragment_air bytes], [fragment_air length], fragment_entry,
		    &shape, &info, why, sizeof(why));
	}
	rw_say_slow("render pipeline", [[fragment name] UTF8String], t0);
	/* dtvmetal_stats: a pipeline made counts, with the time from the same t0
	 * rw_say_slow reads; one that was refused made nothing and counts nothing */
	if (rw_stats_period() != 0 && render != NULL) {
		rw_stats_compile(&rw_counters, rw_stats_ns_since(t0));
	}
	/* and for one that took long, which part (under QEMU the question was whether it was the
	 * translation, the compiling, or waiting for the lock: what is not in the parts is the wait) */
	if (render != NULL && mesa.render_times != NULL) {
		mach_timebase_info_data_t tb;
		mach_timebase_info(&tb);
		uint64_t ms = (mach_absolute_time() - t0) * tb.numer / tb.denom / 1000000ull;
		if (ms >= 1000) {
			double part[5];
			char who[96];
			mesa.render_times(render, part);
			rw_print("  ... of which: fragment %.0f ms, vertex %.0f, link %.0f, compiled %.0f + %.0f, "
			         "and the rest waiting (%s)\n", part[0], part[1], part[2], part[3], part[4],
			         rw_thread_say(who, sizeof(who)));
		}
	}

	if (render == NULL) {
		/* PRINTED as well as returned, and RW_AGAIN because the same specification
		 * is asked for over and over: -fail: puts the sentence in an NSError and
		 * nothing more, and whether anyone ever sees it is then the caller's
		 * business -- CoreAnimation discards this error and retries. A refusal that
		 * reaches no log is a refusal nobody can grep for, which makes the whole
		 * "refused by name" discipline unobservable from a boot: one pipeline
		 * specification was declined 80 times over 42 lives of backboardd before the
		 * vertex layout existed, and that number had to be counted by hand. */
		RW_AGAIN("this render pipeline is refused: %s\n", why);
		/* what the bytes were, once: a module this driver cannot read is named by its first
		 * bytes. macOS's OpenGL over Metal makes its functions with
		 * -newFunctionWithGLCoreIR:inputsDescription:functionType:, and their bitcodeData is a
		 * 76-byte record beginning 02 00 00 00 10 00 00 00, not a module (m27-hw-82). */
		if (strstr(why, "not LLVM bitcode") != NULL) {
			NSData *which = fragment_air;
			const uint8_t *b = [which bytes];
			char hex[3 * 64 + 1] = "";

			for (NSUInteger k = 0; b != NULL && k < [which length] && k < 64; k++) {
				snprintf(hex + 3 * k, sizeof(hex) - 3 * k, "%02x ", b[k]);
			}
			RW_ONCE("the fragment function's bitcodeData, %lu bytes, begins: %s\n",
				(unsigned long)[which length], hex);
		}
		return [self fail:error with:[NSString stringWithUTF8String:why]];
	}
	/* and what the library made of it, in GALLIUM's bits: for any mask but All, None,
	 * green|blue and red|alpha these nibbles must DIFFER from the writeMask printed
	 * above, because the two enumerations number their channels in opposite directions.
	 * A log where 0xe went in and 0xe came back is a log saying nothing reversed them. */
	if (shape.color_count > 0) {
		rw_blend_result(info.blend_enabled_mask, info.color_write_masks);
	}
	DtvMetalRenderPipeline *made = [[DtvMetalRenderPipeline alloc] initWithDtvDevice:self
										      render:render
											info:&info
										  descriptor:descriptor];
	[made dtvSetLinked:fragmentLinked];
	if (gl_vertex_return != nil || gl_fragment_return != nil) {
		DtvGLCoreIRReflection *told = [[DtvGLCoreIRReflection alloc]
		    initWithVertexPluginReturnData:gl_vertex_return
			  fragmentPluginReturnData:gl_fragment_return];

		[told setVertexArguments:rw_render_arguments(render, 0)
			fragmentArguments:rw_render_arguments(render, 1)];
		static _Atomic unsigned said;
		if (atomic_fetch_add(&said, 1) < 4) {
			rw_print("glcoreir: arguments, vertex %s; fragment %s\n",
				 [[[rw_render_arguments(render, 0) valueForKey:@"description"]
				     componentsJoinedByString:@" "] UTF8String],
				 [[[rw_render_arguments(render, 1) valueForKey:@"description"]
				     componentsJoinedByString:@" "] UTF8String]);
		}
		objc_setAssociatedObject(made, &rw_key_glcoreir, told, OBJC_ASSOCIATION_RETAIN);
		[told release];
	}
	return made;
}

/*
 * A pipeline's reflection, read in its functions' AIR (DtvMetalReflection.h), autoreleased. As on
 * Apple's driver there is one only when the options ask for it: MTLPipelineOptionBindingInfo,
 * MTLPipelineOptionBufferTypeInfo or MTLPipelineOptionFailOnBinaryArchiveMiss (Pectin 9750be57,
 * MIT), and all three bring the types of the buffers with them.
 */
#define RW_FAIL_ON_ARCHIVE_MISS ((NSUInteger)(1u << 2))
#define RW_REFLECTION_OPTIONS                                                                      \
	(MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo | RW_FAIL_ON_ARCHIVE_MISS)

static BOOL rw_compositor(void);

/*
 * MTLPipelineOptionFailOnBinaryArchiveMiss (1 << 2): a descriptor carrying binaryArchives gets
 * its pipeline only from them; without archives the option does nothing. RenderBox asks for its
 * general shaders this way with an archive that has no V3D code and builds small ones on nil.
 * WindowServer always gets the pipeline, or QuartzCore falls back to a general shader on another
 * thread. After Pectin 9750be57 (MIT).
 */
static BOOL
rw_archive_miss(id descriptor, NSUInteger options, NSError **error)
{
	if ((options & RW_FAIL_ON_ARCHIVE_MISS) == 0 || rw_compositor()) {
		return NO;
	}
	if (descriptor == nil || ![descriptor respondsToSelector:@selector(binaryArchives)]) {
		return NO;
	}
	NSArray *archives = [descriptor binaryArchives];

	if ([archives count] == 0) {
		return NO;
	}
	for (id archive in archives) {
		if ([archive isKindOfClass:[DtvMetalBinaryArchive class]] &&
		    [(DtvMetalBinaryArchive *)archive dtvFilled]) {
			return NO;
		}
	}
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"MTLLibraryErrorDomain"
					     code:3
					 userInfo:@{
						 NSLocalizedDescriptionKey :
						     @"Unable to find the pipeline's functions in "
						     @"binary archives."
					 }];
	}
	return YES;
}

static bool
rw_reflection_wanted(NSUInteger options)
{
	if ((options & RW_REFLECTION_OPTIONS) == 0) {
		return false;
	}
	if (mesa.reflection.read == NULL || mesa.reflection.free == NULL) {
		RW_ONCE("libdtv-air.dylib has no rwa_module_reflect: it is older than this driver, "
			"and pipelines have no reflection\n");
		return false;
	}
	return true;
}

static struct dtv_reflected_function
rw_reflected(id function)
{
	return (struct dtv_reflected_function){
		.air = function != nil ? rw_function_air(function) : nil,
		.name = [function name],
	};
}

static id
rw_render_reflection(id descriptor, NSUInteger options)
{
	char why[256] = "";

	if (!rw_reflection_wanted(options)) {
		return nil;
	}
	id made = dtv_render_reflection(&mesa.reflection, rw_reflected([descriptor vertexFunction]),
					rw_reflected([descriptor fragmentFunction]),
					[descriptor vertexDescriptor], why, sizeof(why));
	if (made == nil) {
		RW_ONCE("render pipeline %s has no reflection: %s\n",
			[[descriptor label] UTF8String] ?: "(no label)", why);
	}
	return made;
}

static id
rw_compute_reflection(id function, MTLStageInputOutputDescriptor *stage_in, NSUInteger options)
{
	char why[256] = "";

	if (!rw_reflection_wanted(options)) {
		return nil;
	}
	id made = dtv_compute_reflection(&mesa.reflection, rw_reflected(function), stage_in, why,
					 sizeof(why));
	if (made == nil) {
		RW_ONCE("compute pipeline %s has no reflection: %s\n",
			[[function name] UTF8String] ?: "(no name)", why);
	}
	return made;
}

- (id)newRenderPipelineStateWithDescriptor:(id)descriptor
				   options:(NSUInteger)options
				reflection:(id *)reflection
				     error:(NSError **)error
{
	id state = rw_archive_miss(descriptor, options, error)
		       ? nil
		       : [self newRenderPipelineStateWithDescriptor:descriptor error:error];
	if (reflection != NULL) {
		/* A pipeline built from GLCoreIR answers the converter's plugin return data
		 * (glcoreir.m), which AppleMetalOpenGLRenderer reads back out of the
		 * reflection object (gldDictionaryFromPluginReturnData), whatever the options.
		 * Any other answers what its functions' AIR says they take. */
		id gl = state != nil ? objc_getAssociatedObject(state, &rw_key_glcoreir) : nil;
		*reflection = gl != nil ? [[gl retain] autorelease] :
			      state != nil ? rw_render_reflection(descriptor, options) : nil;
	}
	return state;
}

/*
 * The asynchronous forms, and they are not a convenience: without them Metal's own versions
 * send the pipeline request to the nil compiler, return, and NEVER CALL THE HANDLER -- so an
 * application that builds a pipeline asynchronously waits for ever instead of being told no.
 * Reversing the four entry points is what turned that up (0x181aabc48 and 0x181aabccc both
 * end in a stack block handed to the compiler), and a hang is the one failure mode that
 * cannot be read out of a log.
 *
 * Building synchronously and calling the handler at once is allowed: Metal does not promise
 * the handler runs later, only that it runs.
 */
- (void)newRenderPipelineStateWithDescriptor:(id)descriptor
			   completionHandler:(void (^)(id, NSError *))handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithDescriptor:descriptor error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
	[state release];
}

- (void)newRenderPipelineStateWithDescriptor:(id)descriptor
				     options:(NSUInteger)options
			   completionHandler:(void (^)(id, id, NSError *))handler
{
	NSError *error = nil;
	id reflection = nil;
	id state = [self newRenderPipelineStateWithDescriptor:descriptor
						     options:options
						  reflection:&reflection
						       error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

- (id)newRenderPipelineStateWithTileDescriptor:(id)descriptor
				       options:(NSUInteger)options
				    reflection:(id *)reflection
					 error:(NSError **)error
{
	if (reflection != NULL) {
		*reflection = nil;
	}
	if (rw_archive_miss(descriptor, options, error)) {
		return nil;
	}
	return [self fail:error with:@"tile pipelines are not implemented"];
}

- (void)newRenderPipelineStateWithTileDescriptor:(id)descriptor
					 options:(NSUInteger)options
			       completionHandler:(void (^)(id, id, NSError *))handler
{
	NSError *error = nil;

	(void)[self newRenderPipelineStateWithTileDescriptor:descriptor
						     options:options
						  reflection:NULL
						       error:&error];
	if (handler != NULL) {
		handler(nil, nil, error);
	}
}

/*
 * The mesh forms are the opposite hazard: they are NOT routed through the compiler, they ask
 * the mesh descriptor for a plain render pipeline descriptor and re-enter one of the four
 * forms above on self (0x181aabf60 and its three neighbours). Inherited, they would hand a
 * mesh pipeline to a vertex-and-fragment builder and produce something built wrong instead of
 * a refusal. Mesh shaders are an A14-and-later feature and nothing here implements them.
 */
- (id)newRenderPipelineStateWithMeshDescriptor:(id)descriptor
				       options:(NSUInteger)options
				    reflection:(id *)reflection
					 error:(NSError **)error
{
	if (reflection != NULL) {
		*reflection = nil;
	}
	if (rw_archive_miss(descriptor, options, error)) {
		return nil;
	}
	return [self fail:error with:@"mesh pipelines are not implemented, and the inherited "
				     @"path would have built this one as a vertex pipeline"];
}

- (void)newRenderPipelineStateWithMeshDescriptor:(id)descriptor
					 options:(NSUInteger)options
			       completionHandler:(void (^)(id, id, NSError *))handler
{
	NSError *error = nil;

	(void)[self newRenderPipelineStateWithMeshDescriptor:descriptor options:options
						 reflection:NULL error:&error];
	if (handler != NULL) {
		handler(nil, nil, error);
	}
}

/* A texture is Metal's descriptor handed through to the compiler library in Metal's own
 * terms; a pixel format it cannot translate is refused by name, because a format that is
 * almost right computes a wrong picture instead of failing. */
/*
 * THE SELECTORS THE PROTOCOLS DO NOT LIST, and this is the second time one of them has killed a
 * process. owes.py counts what the protocols require and found nothing missing; these are
 * declared on Apple's counterpart CLASSES -- AGXA11FamilyDevice and IOGPUMetalDevice -- which our
 * device does not descend from, so nothing in the chain answers them and no protocol says so.
 * tools/metal/owesclass.py counts that other list: 343 such selectors, 72 of which something in
 * this image actually sends, and NONE of the 72 behind a -respondsToSelector:. QuartzCore does not
 * ask, it sends. So every one of them is terminate(), not a composite that merely looks wrong --
 * which is what setProtectionOptions: did to the window server and what the first of these just
 * did to mediaserverd.
 *
 * A texture LAYOUT answers bytes-per-row, image stride, size and alignment for a descriptor
 * without allocating anything, so CoreAnimation can size an IOSurface before it has a texture.
 * nil is the honest answer rather than a measured one: CA::Render::new_mtl_texture_layout hands
 * our result straight back to its own caller, and that caller is in no other image of this cache,
 * so whether a nil is tolerated is unknown. If the log says it is not, the next step is a small
 * object over the arithmetic -newTextureWithDescriptor: below already does.
 */
- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)descriptor
			isHeapOrBufferBacked:(BOOL)backed
{
	(void)descriptor;
	(void)backed;
	RW_ONCE("a texture layout was asked for and this driver has none to give; "
		"CoreAnimation sizes a surface with it before any texture exists, and nil is the "
		"answer until a boot says nil is not tolerated\n");
	return nil;
}

/*
 * A resource group names resources whose cache lines the GPU may drop at the end of a pass -- an
 * AGX cache-management optimisation this port has no control over. nil here is not a guess: the
 * caller tests it (cbz x0 in CA::OGL::MetalContext::mark_cache_drop_hints) and composites without
 * it, and a nil also leaves the counter at zero, which makes -encodeCacheHintTag:... and
 * -encodeCacheHintFinalize:... unreachable. One nil answers three selectors, which is the right
 * shape: refuse where the decision is made rather than at each leaf.
 */
- (id)newResourceGroupFromResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources;
	(void)count;
	return nil;
}

/*
 * Overriding this keeps _MTLDevice's own body from running on our device, and that body is what
 * sends -copyIOSurfaceSharedTextureProperties: and -sparseSurfaceDefaultValue, neither of which
 * we answer. So one override closes three. It agrees with -newSharedTextureHandle below, which
 * answers nil for the same reason: nothing here is shared between processes.
 */
- (id)newSharedTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	(void)descriptor;
	return nil;
}

/*
 * A texture over memory the CALLER allocated, which CoreAnimation's update_texture stores and
 * uses (docs/metal.md 10.48, selector 5 of the class-declared list). It is answered by name
 * rather than left unrecognized, because an unrecognized selector is terminate() and a named nil
 * is a line in the log -- mediaserverd died 43 times on the one above this before it was
 * answered at all.
 *
 * nil and not a texture, because the contract has no call for it. rwa_texture_from_surface takes
 * an IOSurface, which the kernel hands over as a buffer (kHakiosSurface); a bare pointer into
 * the caller's address space is a different import, and a texture made by copying instead would
 * be wrong in a way nothing would report: the caller writes to its own pages and expects the
 * texture to change.
 */
- (id)newTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length
		     descriptor:(MTLTextureDescriptor *)descriptor
		    deallocator:(void (^)(void *, NSUInteger))deallocator
{
	(void)bytes;
	(void)length;
	(void)descriptor;
	(void)deallocator;
	RW_ONCE("a texture over the caller's own memory was asked for, and the "
		"contract has no import for a bare pointer -- only for an IOSurface. Copying "
		"instead would be worse than nil: the caller writes to its pages and expects the "
		"texture to follow\n");
	return nil;
}

/*
 * A texture over the caller's pages with NO buffer at all -- CoreAnimation's "client storage"
 * texture. WindowServer asks for one over the desktop icon's pixels (harvest m27-mu-37:
 * "nil client storage texture from buffer: [b:… o:0000 l:004000], w:64 h:64 bpr:256 bpi:16384"),
 * and until now this selector reached only the tolerant forwarder, which answered 0, and the icon's
 * layer was dropped at the next recompose. (The call site, read out of QuartzCore of 27.2.1 at
 * 0x18df62c28: -[device newTiledTextureWithBytesNoCopy:length:descriptor:offset:bytesPerRow:],
 * after -supportsBufferlessClientStorageTexture answered yes.)
 *
 * Served the way a texture over a buffer is served (-[DtvMetalBuffer
 * newTextureWithDescriptor:offset:bytesPerRow:], which iconservicesagent has used successfully
 * since m27-mu-32): a no-copy buffer over the caller's pages -- copied now and again whenever
 * they change, as -newBufferWithBytesNoCopy: does -- and a texture over that buffer with the row
 * pitch given. What is lost is the zero-copy: a write the caller makes to its pages afterwards
 * is seen only when the buffer is looked at again, and the GPU's writes are copied back to the
 * pages. Both are the same trade the buffer path already makes.
 */
- (id)newTiledTextureWithBytesNoCopy:(void *)bytes
			     length:(NSUInteger)length
			 descriptor:(MTLTextureDescriptor *)descriptor
			    offset:(NSUInteger)offset
			bytesPerRow:(NSUInteger)bytesPerRow
{
	NSUInteger height = [descriptor height] ? [descriptor height] : 1;

	if (bytes == NULL || bytesPerRow == 0 || [descriptor textureType] != MTLTextureType2D ||
	    offset + bytesPerRow * (height - 1) > length) {
		RW_ONCE("a client storage texture was asked for that this driver cannot copy "
			"(a 2D one, inside the given length, with its rows given, is what it can)\n");
		return nil;
	}
	id buffer = [self newBufferWithBytesNoCopy:bytes length:length options:0 deallocator:nil];
	id texture = buffer != nil ?
	    [buffer newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow] : nil;

	[buffer release];
	if (texture == nil) {
		return nil;
	}
	RW_ONCE("client storage texture %lux%lu bpr %lu: a texture over a no-copy buffer of the "
		"caller's pages, copied again when they change and written back when the GPU draws into it\n",
		(unsigned long)[descriptor width], (unsigned long)[descriptor height],
		(unsigned long)bytesPerRow);
	return texture;
}

- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	char why[256] = { 0 };

	if (_mesa == NULL) {
		rw_print("a texture needs the compiler library\n");
		return nil;
	}
	struct rwa_texture_shape shape = {
		.pixel_format = (unsigned)[descriptor pixelFormat],
		.type = (unsigned)[descriptor textureType],
		.width = (unsigned)[descriptor width],
		.height = (unsigned)[descriptor height],
		.depth = (unsigned)[descriptor depth],
		.array_length = (unsigned)[descriptor arrayLength],
		.mip_levels = (unsigned)[descriptor mipmapLevelCount],
		.sample_count = (unsigned)[descriptor sampleCount],
		.usage = (unsigned)[descriptor usage],
	};
	/* dtvmetal_stats: every texture this file makes goes through this one call (the second
	 * line's "textures", stats.h) -- a texture over a buffer, a client-storage one and a
	 * drawable the kernel would not import all reach -newTextureWithDescriptor:. A refused
	 * creation made nothing and counts nothing, as a refused pipeline does. */
	uint64_t t_texture = rw_stats_period() != 0 ? mach_absolute_time() : 0;
	struct rwa_texture *texture = MESA(texture_create, _mesa, &shape, why, sizeof(why));

	if (t_texture != 0 && texture != NULL) {
		rw_stats_texture(&rw_counters, rw_stats_ns_since(t_texture));
	}
	if (texture == NULL) {
		rw_print("%s\n", why);
		return nil;
	}
	return [[DtvMetalTexture alloc] initWithDtvDevice:self
							 texture:texture
							   shape:&shape];
}

/* The sampler's own base class exists and owes its protocol nothing, so this is the cheapest
 * object in the driver: the state goes to the compiler library, which maps it the same way it
 * maps a shader's own `constexpr sampler` word -- one vocabulary, so the two can be checked
 * against each other (docs/air.md 3.3). */
- (id)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor
{
	char why[256] = { 0 };

	if (_mesa == NULL) {
		rw_print("a sampler needs the compiler library\n");
		return nil;
	}
	struct rwa_sampler_state state = {
		.address = { (unsigned)[descriptor sAddressMode],
			     (unsigned)[descriptor tAddressMode],
			     (unsigned)[descriptor rAddressMode] },
		.min_filter = (unsigned)[descriptor minFilter],
		.mag_filter = (unsigned)[descriptor magFilter],
		.mip_filter = (unsigned)[descriptor mipFilter],
		.compare_function = (unsigned)[descriptor compareFunction],
		.max_anisotropy = (unsigned)[descriptor maxAnisotropy],
		.normalized_coordinates = [descriptor normalizedCoordinates] ? 1 : 0,
		.lod_min = [descriptor lodMinClamp],
		.lod_max = [descriptor lodMaxClamp],
		.border_color = (unsigned)[descriptor borderColor],
	};
	struct rwa_sampler *sampler = MESA(sampler_create, _mesa, &state, why, sizeof(why));

	if (sampler == NULL) {
		rw_print("%s\n", why);
		return nil;
	}
	DtvMetalSampler *object = [[DtvMetalSampler alloc] initWithDtvDevice:self
										  sampler:sampler
									       descriptor:descriptor];
	[object setDtvState:&state];
	return object;
}

/*
 * The depth/stencil state, which _MTLDevice does not implement at all: unlike -compiler,
 * whose body is `mov x0, #0; ret`, this selector is simply absent from the base class's
 * method list, so the whole of it is a driver's. (Apple's own is AGXA11FamilyDepthStencilState
 * over the same _MTLDepthStencilState this one inherits.)
 *
 * MTLDepthStencilDescriptor is read here, in Metal's words, and translated by the compiler
 * library -- which is where the two enumerations that do NOT line up are turned over:
 * MTLStencilOperationInvert is 5 and Gallium's INVERT is 7, so a cast would turn "invert the
 * stencil" into "increment it and wrap", and that is a different picture rather than a
 * failure. This side only reads properties and names them.
 */
- (id)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)descriptor
{
	char why[256] = { 0 };

	if (descriptor == nil) {
		rw_print("a depth/stencil state needs a descriptor\n");
		return nil;
	}
	if (_mesa == NULL) {
		rw_print("a depth/stencil state needs the compiler library\n");
		return nil;
	}
	if (mesa.depth_stencil_create == NULL) {
		rw_print("this compiler library has no depth/stencil state, so it "
		         "is older than this driver and cannot test depth\n");
		return nil;
	}

	/* frontFaceStencil and backFaceStencil are null_resettable: the setter takes nil
	 * and the getter hands back Metal's default descriptor, so both are read without a
	 * nil check -- and when one is nil anyway, the zeroed face left behind is compare
	 * Always with every operation Keep, which is that same default. */
	MTLStencilDescriptor *faces[2] = { [descriptor frontFaceStencil],
					   [descriptor backFaceStencil] };
	struct rwa_depth_stencil_state state = {
		.depth_compare_function = (unsigned)[descriptor depthCompareFunction],
		.depth_write_enabled = [descriptor isDepthWriteEnabled] ? 1 : 0,
	};
	struct rwa_stencil_face *out[2] = { &state.front, &state.back };

	for (unsigned i = 0; i < 2; i++) {
		if (faces[i] == nil) {
			*out[i] = (struct rwa_stencil_face){
				.compare_function = MTLCompareFunctionAlways,
				.read_mask = 0xffffffff, .write_mask = 0xffffffff,
			};
			continue;
		}
		*out[i] = (struct rwa_stencil_face){
			.compare_function = (unsigned)[faces[i] stencilCompareFunction],
			.stencil_fail_operation = (unsigned)[faces[i] stencilFailureOperation],
			.depth_fail_operation = (unsigned)[faces[i] depthFailureOperation],
			.depth_stencil_pass_operation =
			    (unsigned)[faces[i] depthStencilPassOperation],
			.read_mask = (unsigned)[faces[i] readMask],
			.write_mask = (unsigned)[faces[i] writeMask],
		};
	}

	struct rwa_depth_stencil *made = MESA(depth_stencil_create, _mesa, &state, why,
								   sizeof(why));

	if (made == NULL) {
		rw_print("%s\n", why);
		return nil;
	}
	return [[DtvMetalDepthStencilState alloc] initWithDtvDevice:self
								     state:made
								descriptor:descriptor];
}

/* _MTLDevice's own newCommandQueue and newCommandQueueWithMaxCommandBufferCount: are real
 * and both end here, where its body is `mov x0, #0; ret` (0x181aac688) -- a refusal that
 * announces itself as nothing at all. */
/*
 * -[MTLDevice newArgumentEncoderWithArguments:], the path an application takes when it
 * describes the set itself instead of taking it from a shader.
 *
 * Everything this encoder needs is in the descriptors -- how many members, which kind
 * each is, and therefore the length and the alignment -- and that is the whole of the
 * layout, because the records are keyed by Metal's `[[id(n)]]` and the FLAT index each
 * member is bound at comes from the pipeline's own shader at the draw. So an encoder made
 * this way records exactly as one made from a module does.
 *
 * Three shapes are refused BY NAME rather than encoded into something, each because the
 * frontend refuses the matching shader when it translates it (docs/air.md 8.2.1), so a
 * record of ours could never be asked for:
 *
 *   - a member that is not a pointer, a texture or a sampler: a VALUE inside the set,
 *     which this frontend binds nothing for;
 *   - an array of descriptors (arrayLength above 1), which no module in reach declares
 *     and which a shader could index at run time;
 *   - indices with a gap in them. Metal's own encodedLength is over the highest index, so
 *     a set declaring [[id(0)]] and [[id(5)]] is 48 bytes and not 16 -- and this library
 *     answers 8 bytes per member. Saying so is better than handing back a length the
 *     application would allocate too little memory from.
 */
- (id)newArgumentEncoderWithArguments:(NSArray *)arguments
{
	struct rwa_argbuf_layout layout = { 0 };
	NSUInteger count = [arguments count];

	if (mesa.argbuf_encode_buffer == NULL || mesa.module_argbufs == NULL) {
		rw_print("this compiler library has no argument buffers in it, so "
		         "an encoder would record what no draw could read\n");
		return nil;
	}
	if (count == 0 || count > RWA_MAX_ARGBUF_MEMBERS) {
		rw_print("an argument encoder of %lu members: this driver records "
		         "1 to %u\n", (unsigned long)count, RWA_MAX_ARGBUF_MEMBERS);
		return nil;
	}
	layout.metal_index = ~0u;      /* the application binds it where it likes */
	layout.alignment = 8;
	layout.member_count = (unsigned)count;
	layout.encoded_length = 8 * (unsigned)count;

	uint64_t seen = 0;
	for (NSUInteger i = 0; i < count; i++) {
		MTLArgumentDescriptor *d = [arguments objectAtIndex:i];
		NSUInteger index = [d index];
		NSUInteger type = [d dataType];
		NSUInteger array = [d arrayLength];
		unsigned kind;

		switch (type) {
		case MTLDataTypePointer: kind = RWA_ARGBUF_BUFFER; break;
		case MTLDataTypeTexture: kind = RWA_ARGBUF_TEXTURE; break;
		case MTLDataTypeSampler: kind = RWA_ARGBUF_SAMPLER; break;
		default:
			rw_print("member %lu of this argument encoder is "
			         "MTLDataType %lu, and this port binds a buffer, a texture or a "
			         "sampler member: a value inside a set is refused when the "
			         "shader is translated\n", (unsigned long)index,
			         (unsigned long)type);
			return nil;
		}
		if (array > 1) {
			rw_print("member %lu of this argument encoder is an array "
			         "of %lu descriptors, and this port's frontend refuses a member "
			         "spanning more than one descriptor index\n",
			         (unsigned long)index, (unsigned long)array);
			return nil;
		}
		if (index >= count || (seen & (1ull << index)) != 0) {
			rw_print("this argument encoder has %lu members and one of "
			         "them is index %lu: Metal's encodedLength is over the highest "
			         "index, so this driver will not answer a length for indices "
			         "with a gap or a repeat in them\n", (unsigned long)count,
			         (unsigned long)index);
			return nil;
		}
		seen |= 1ull << index;
		layout.members[i].id = (unsigned)index;
		layout.members[i].kind = kind;
		/* The flat index is the SHADER's to allocate, and there is no shader here:
		 * the draw takes it from the pipeline's own resource list, where the member
		 * is named by (set, id) exactly as the application named it. */
		layout.members[i].index = ~0u;
	}
	return [[DtvMetalArgumentEncoder alloc] initWithDtvDevice:self layout:&layout
							      fromModule:NO];
}

/* The Darwin 16 form, which takes a reflection object (MTLBufferBinding) instead of
 * descriptors. Declined by name: a pipeline's reflection here has such objects
 * (DtvMetalReflection.h), with the ids of the members, but an encoder needs the layout of
 * the function's own module, which the object does not name. */
- (id)newArgumentEncoderWithBufferBinding:(id)binding
{
	(void)binding;
	rw_print("-newArgumentEncoderWithBufferBinding: is not implemented on this port; "
	         "ask a function for an encoder (-newArgumentEncoderWithBufferIndex:) or "
	         "describe the set with MTLArgumentDescriptors\n");
	return nil;
}

/*
 * And the function path, which the method installed into Metal's own _MTLFunction
 * forwards here.
 * The layout is read out of the function's bitcode -- the one thing this port has that
 * Metal's reflection has not -- so the numbers are the module's own.
 */
- (id)dtvArgumentEncoderForFunction:(id)function bufferIndex:(NSUInteger)index
{
	static SEL bitcode;

	if (bitcode == NULL) {
		bitcode = sel_getUid("bitcodeData");
	}
	if (_mesa == NULL || mesa.module_argbufs == NULL) {
		rw_print("no compiler library, so the argument buffer layout of "
		         "this function cannot be read\n");
		return nil;
	}
	if (function == nil || ![function respondsToSelector:bitcode]) {
		rw_print("this function does not answer bitcodeData, so its "
		         "argument buffers cannot be read\n");
		return nil;
	}
	NSData *air = rw_function_air(function);

	if (air == nil || [air length] == 0) {
		rw_print("this function has no bitcode\n");
		return nil;
	}

	char why[512] = { 0 };
	struct rwa_argbuf_layout sets[8];
	unsigned count = 0;

	if (MESA(module_argbufs, _mesa, [air bytes], [air length],
				[[function name] UTF8String], sets,
				(unsigned)(sizeof(sets) / sizeof(sets[0])), &count, why,
				sizeof(why)) != 0) {
		/* the frontend's own sentence, passed through: it names what it refused */
		rw_print("%s\n", why);
		return nil;
	}
	for (unsigned i = 0; i < count; i++) {
		if (sets[i].metal_index != (unsigned)index) {
			continue;
		}
		return [[DtvMetalArgumentEncoder alloc] initWithDtvDevice:self
									  layout:&sets[i]
								      fromModule:YES];
	}
	/* Metal's own words for this, and its own reason: there is no argument buffer at
	 * that index. Ours says which indices there ARE, because an application that asked
	 * for the wrong one has no other way to find out. */
	char which[96] = "";

	for (unsigned i = 0; i < count; i++) {
		char one[16];

		snprintf(one, sizeof(one), "%s%u", i ? ", " : " at ", sets[i].metal_index);
		strlcat(which, one, sizeof(which));
	}
	rw_print("bufferIndex %lu does not identify an argument buffer: this function "
	         "declares %u%s\n", (unsigned long)index, count, which);
	return nil;
}

- (id)newCommandQueueWithDescriptor:(id)descriptor
{
	/* Apple's own -newCommandQueue and -newCommandQueueWithMaxCommandBufferCount: build a
	 * descriptor and end here, so one usually arrives; when this is called directly with
	 * nil, one is made, because the base class validates it and refuses nil. */
	Class cqd = objc_getClass("MTLCommandQueueDescriptorInternal");
	if (cqd == Nil) {
		cqd = NSClassFromString(@"MTLCommandQueueDescriptor");
	}
	id use = descriptor != nil ? [[descriptor retain] autorelease] :
	    (cqd != Nil ? [[[cqd alloc] init] autorelease] : nil);

	return [[DtvMetalCommandQueue alloc] initWithDtvDevice:self descriptor:use];
}

/* dtvmetal_ci: Core Image's step after reading a stitchable function's reflection is
 * function stitching (-newLibraryWithStitchedDescriptor:error:). _MTLDevice's own
 * answer routes through -compiler, which is nil here, so the result is nil; the
 * override only logs that the step arrived, with the result, the error and the number
 * of function graphs, and changes nothing. The method is SPI, absent from the SDK
 * headers, so the super call goes through objc_msgSendSuper. */
- (id)newLibraryWithStitchedDescriptor:(id)descriptor error:(NSError **)error
{
	static SEL sel;
	id result;
	NSUInteger graphs = 0;
	struct objc_super super_info = { self, class_getSuperclass([DtvMetalDevice class]) };

	if (sel == NULL) {
		sel = sel_getUid("newLibraryWithStitchedDescriptor:error:");
	}
	result = ((id (*)(struct objc_super *, SEL, id, NSError **))objc_msgSendSuper)(
	    &super_info, sel, descriptor, error);
	if (rw_stitchable_enabled() &&
	    [descriptor respondsToSelector:@selector(functionGraphs)]) {
		graphs = [(NSArray *)[descriptor functionGraphs] count];
	}
	if (rw_stitchable_enabled() && (rw_rules() & RW_AUTO_CORE_IMAGE) == 0) {
		rw_print("newLibraryWithStitchedDescriptor: result %s, error %s, %lu function "
			 "graphs\n", result != nil ? "made" : "nil",
			 error != NULL && *error != nil ?
				 [[*error description] UTF8String] : "(none)",
			 (unsigned long)graphs);
	}
	return result;
}

/*
 * Where subsystem (1) is finally asked to do its work.
 *
 * Both pipeline entry points of _MTLDevice route through -[_MTLDevice compiler], which is
 * `mov x0, #0; ret`, so a driver that leaves them alone gets nil and no error -- which is
 * exactly what this device did before this method existed. Overriding them, as AGX does, is
 * what keeps us out of Apple's compiler: the AIR comes from the function object and goes to
 * our own front end.
 *
 * The cost of that road, named in docs/metal.md 10.7: with -compiler still nil,
 * -newFunctionWithName:constantValues: and -[MTLFunction reflectionWithOptions:] return nil,
 * because those go through the compiler inside Metal's own classes where we cannot reach.
 */
- (id)newComputePipelineStateWithDescriptor:(id)descriptor
				    options:(NSUInteger)options
				 reflection:(id *)reflection
				      error:(NSError **)error
{
	id state = rw_archive_miss(descriptor, options, error)
		       ? nil
		       : [self pipelineForFunction:[descriptor computeFunction]
					descriptor:descriptor
					     error:error];

	if (reflection != NULL) {
		*reflection = state != nil ?
		    rw_compute_reflection([descriptor computeFunction],
					  [descriptor respondsToSelector:@selector(stageInputDescriptor)] ?
					      [descriptor stageInputDescriptor] : nil,
					  options) : nil;
	}
	return state;
}

- (id)newComputePipelineStateWithDescriptor:(id)descriptor error:(NSError **)error
{
	return [self pipelineForFunction:[descriptor computeFunction] descriptor:descriptor
				  error:error];
}

/* _MTLDevice's own version of this builds an MTLComputePipelineDescriptorInternal and
 * re-sends to self, so overriding it is not strictly needed -- but a descriptor is what the
 * pipeline state's base class demands, and making one here keeps the three entry points
 * reaching the same code with the same arguments. */
/* The same hole on the compute side, and the same reason. */
- (void)newComputePipelineStateWithFunction:(id)function
			  completionHandler:(void (^)(id, NSError *))handler
{
	NSError *error = nil;
	id state = [self newComputePipelineStateWithFunction:function error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
	[state release];
}

/* The two with options, of a function alone. Metal's own synchronous one builds a descriptor and
 * comes back to this device; its asynchronous one goes to the compiler like the others. */
- (id)newComputePipelineStateWithFunction:(id)function
				  options:(NSUInteger)options
			       reflection:(id *)reflection
				    error:(NSError **)error
{
	id state = [self newComputePipelineStateWithFunction:function error:error];

	if (reflection != NULL) {
		*reflection = state != nil ? rw_compute_reflection(function, nil, options) : nil;
	}
	return state;
}

- (void)newComputePipelineStateWithFunction:(id)function
				    options:(NSUInteger)options
			  completionHandler:(void (^)(id, id, NSError *))handler
{
	NSError *error = nil;
	id reflection = nil;
	id state = [self newComputePipelineStateWithFunction:function
						    options:options
						 reflection:&reflection
						      error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

- (void)newComputePipelineStateWithDescriptor:(id)descriptor
				      options:(NSUInteger)options
			    completionHandler:(void (^)(id, id, NSError *))handler
{
	NSError *error = nil;
	id reflection = nil;
	id state = [self newComputePipelineStateWithDescriptor:descriptor
						      options:options
						   reflection:&reflection
							error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

- (id)newComputePipelineStateWithFunction:(id)function error:(NSError **)error
{
	Class internal = objc_getClass("MTLComputePipelineDescriptorInternal");
	id descriptor = internal != Nil ? [[internal alloc] init] :
	    (id)[[MTLComputePipelineDescriptor alloc] init];

	if (descriptor == nil) {
		return [self fail:error with:@"no pipeline descriptor class to build one from"];
	}
	[descriptor setComputeFunction:function];
	id state = [self pipelineForFunction:function descriptor:descriptor error:error];

	[descriptor release];
	return state;
}

/* One place where a function becomes a pipeline, so that the three entry points above
 * cannot drift apart. */
- (id)pipelineForFunction:(id)function descriptor:(id)descriptor error:(NSError **)error
{
	static SEL bitcode;
	static unsigned said_stitch;

	if (bitcode == NULL) {
		bitcode = sel_getUid("bitcodeData");
	}
	/* dtvmetal_ci: Core Image's next step after reading a stitchable function's
	 * reflection is function stitching, then a compute pipeline from the stitched
	 * result. Log the function's name so the arrival of that step is visible; no
	 * behaviour change. */
	if (rw_stitchable_enabled() && (rw_rules() & RW_AUTO_CORE_IMAGE) == 0 && said_stitch++ < 8) {
		rw_print("compute pipeline from descriptor: function %s\n",
			 [[[function name] description] UTF8String] ?: "(nil)");
	}
	if (function == nil) {
		return [self fail:error with:@"the descriptor has no compute function"];
	}
	if (_mesa == NULL) {
		return [self fail:error with:@"there is no GPU compiler here: libdtv-air.dylib "
					     @"is missing or could not open a device"];
	}
	if (![function respondsToSelector:bitcode]) {
		return [self fail:error with:@"this function does not answer bitcodeData, so its "
					     @"AIR cannot be read"];
	}
	NSData *air = rw_function_air(function);

	if (air == nil || [air length] == 0) {
		return [self fail:error with:@"the function has no bitcode"];
	}

	/* The descriptor's stage-in, for a kernel with [[stage_in]] attributes: what the library reads
	 * them out of (rwa_stage_in_register). VFX's particle kernels and CoreRE3DGS's take theirs so. */
	MTLStageInputOutputDescriptor *sid =
	    [descriptor respondsToSelector:@selector(stageInputDescriptor)]
		? [descriptor stageInputDescriptor] : nil;
	if (sid != nil && mesa.stage_in_register != NULL) {
		struct rwa_stage_in si;
		bool any = false;

		memset(&si, 0, sizeof(si));
		for (unsigned i = 0; i < 31; i++) {
			MTLAttributeDescriptor *a = [[sid attributes] objectAtIndexedSubscript:i];
			MTLBufferLayoutDescriptor *l = [[sid layouts] objectAtIndexedSubscript:i];

			si.attribute[i].format = (unsigned)[a format];
			si.attribute[i].offset = (unsigned)[a offset];
			si.attribute[i].buffer_index = (unsigned)[a bufferIndex];
			si.layout[i].stride = (unsigned)[l stride];
			si.layout[i].step_function = (unsigned)[l stepFunction];
			si.layout[i].step_rate = (unsigned)[l stepRate];
			any |= si.attribute[i].format != 0;
		}
		si.index_buffer_index = (unsigned)[sid indexBufferIndex];
		si.index_type = (unsigned)[sid indexType];
		if (any) {
			MESA_VOID(stage_in_register, [air bytes], [air length], &si);
		}
	}

	/* MTLComputePipelineDescriptor.linkedFunctions: what the kernel calls by name or out of a
	 * visible function table (CoreImage's ubershader), registered as a render pipeline's are */
	NSArray *linked = [descriptor respondsToSelector:@selector(linkedFunctions)]
				? rw_register_linked([descriptor linkedFunctions], air, [descriptor label]) : nil;

	char why[512] = { 0 };
	struct rwa_compute_info info = { 0 };
	uint64_t t0 = mach_absolute_time();
	struct rwa_compute *compute;
	if (mesa.set_pipe_lock != NULL) {
		/* A translation and nothing else: the library makes the context's part at the first dispatch.
		 * Under the lock, every draw of the process waited for it, a second and more for a large
		 * kernel (after Pectin 5f9ffca, MIT). A render pipeline's lock is the library's to take. */
		compute = mesa.compute_create(_mesa, [air bytes], [air length], [[function name] UTF8String],
					      &info, why, sizeof(why));
	} else {
		compute = MESA(compute_create, _mesa, [air bytes], [air length], [[function name] UTF8String],
			       &info, why, sizeof(why));
	}
	rw_say_slow("compute pipeline", [[function name] UTF8String], t0);
	/* dtvmetal_stats: as the render pipeline above */
	if (rw_stats_period() != 0 && compute != NULL) {
		rw_stats_compile(&rw_counters, rw_stats_ns_since(t0));
	}
	if (compute == NULL) {
		/* The front end's own sentence, passed through rather than replaced: it says
		 * which construct it refused, and an application can act on that. Said here too, as a
		 * render pipeline's is: CoreImage draws nothing then, and System Settings' icons had lost
		 * their symbols without a line about it on the board's console. */
		RW_AGAIN("the compute pipeline %s is refused: %s\n", [[function name] UTF8String], why);
		return [self fail:error with:[NSString stringWithUTF8String:why]];
	}
	DtvMetalComputePipeline *made = [[DtvMetalComputePipeline alloc] initWithDtvDevice:self
											    compute:compute
											       info:&info
											 descriptor:descriptor
											       name:[function name]];
	[made dtvSetLinked:linked];
	return made;
}

- (id)fail:(NSError **)error with:(NSString *)reason
{
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"DtvMetal" code:1
					 userInfo:@{ NSLocalizedDescriptionKey: reason }];
	}
	return nil;
}

/*
 * The rest of what MTLDevice and MTLDeviceSPI require.
 *
 * Measured on the phone: 44 of the methods those two protocols require are answered by
 * nothing in the _MTLDevice chain (docs/metal.md 10.8). Until they are answered, any
 * application that asks one gets "unrecognized selector" and dies -- and that matters more
 * than it looks, because the gates inside Metal are assertions, so a process that asks a
 * question this device cannot answer does not degrade, it aborts, and launchd restarts it.
 *
 * So each of these answers, and each answers HONESTLY: a capability we have not got is
 * declined rather than claimed, a quantity we do not track says so in its comment rather
 * than inventing a number that something would then rely on. Where a number is a placeholder
 * it is marked as one; where the right authority is the compiler library rather than this
 * file, that is written down, because the next person to touch it will want to know.
 */

- (uint64_t)registryID
{
	/* Not invented: the registry's own identifier for the service Metal handed us. */
	uint64_t id = 0;

	if (_acceleratorService != IO_OBJECT_NULL &&
	    IORegistryEntryGetRegistryEntryID(_acceleratorService, &id) == KERN_SUCCESS) {
		return id;
	}
	return 0;
}

/*
 * MTLCopyDeviceForRegistryID() answers [[service weakDevice] _deviceWrapper]. MTLIOAccelDevice answers its
 * wrapper or itself there; _MTLDevice, this class's parent, answers nil: every caller is told that no device has
 * the identifier -registryID gave it. VFX, which draws the login window's avatars, keeps its resource manager in
 * a weak-to-strong map under that answer: the nil key is dropped, the manager is released, and the next message
 * to it kills SecurityAgent.
 *
 * dtvmetal_wrapper=1 answers the device itself in every process but WindowServer, =2 there as well: CoreDisplay
 * asks too, and with a device it builds a Metal context of its own at a screen's registration, not measured yet.
 */
static bool
rw_wrapper_enabled(void)
{
	static int enabled = -1;

	if (enabled < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;
		int mode = 0;

		if (dtv_boot_args(args, &size) == 0 &&
		    (at = strstr(args, "dtvmetal_wrapper=")) != NULL && (at == args || at[-1] == ' ')) {
			mode = at[strlen("dtvmetal_wrapper=")] - '0';
		}
		enabled = mode == 2 || (mode == 1 && strcmp(getprogname(), "WindowServer") != 0);
		if (enabled) {
			rw_print("dtvmetal_wrapper=%d: MTLCopyDeviceForRegistryID answers this device\n", mode);
		}
	}
	return enabled;
}

- (id)_deviceWrapper
{
	return rw_wrapper_enabled() ? self : nil;
}

/* The a635 runs up to 1024 threads in a threadgroup, which is also what every pipeline the
 * compiler library has compiled reports back (10.15). The per-dimension limits are Metal's
 * usual shape for that; the authority should become the library itself once the contract has
 * a call for it. */
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 64); }

/* The number _MTLDevice's own limits table was filled with for this feature profile. Also a
 * placeholder in the same sense: the hardware's figure belongs to Mesa, not here. */
- (NSUInteger)maxThreadgroupMemoryLength { return 16384; }

- (BOOL)hasUnifiedMemory { return YES; }   /* one memory on this SoC, shared with the CPU */

/*
 * The memory the GPU may really hold, read once: the dtvgpu_mem= boot argument when it is
 * there (MiB, the unit the kernel's own quota reads it in, patch 0201), else an eighth of the
 * machine's memory, never under 512 MiB and never over 4 GiB (gpu_memory.h, checked on the
 * host). Two of these are read by applications deciding how much to allocate, so they answer
 * that figure rather than 0, which would read as "allocate nothing". -currentAllocatedSize
 * stays 0: nothing here tracks allocation yet.
 */
static uint64_t
rw_gpu_memory_size(void)
{
	static uint64_t size;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t args_size = sizeof(args) - 1;
		uint64_t memsize = 0;
		size_t memsize_size = sizeof(memsize);

		if (dtv_boot_args(args, &args_size) != 0) {
			args[0] = '\0';
		}
		(void)sysctlbyname("hw.memsize", &memsize, &memsize_size, NULL, 0);
		size = rw_gpu_memory_bytes(args, memsize);
	});
	return size;
}

- (uint64_t)recommendedMaxWorkingSetSize { return rw_gpu_memory_size(); }
- (uint64_t)currentAllocatedSize         { return 0; }
- (uint64_t)sharedMemorySize             { return rw_gpu_memory_size(); }
- (uint64_t)dedicatedMemorySize          { return 0; }   /* none: the memory is shared */
- (uint64_t)maxBufferLengthInternal      { return 256ULL << 20; }

- (BOOL)isLowPower      { return NO; }
- (BOOL)isHeadless      { return NO; }
- (BOOL)isRemovable     { return NO; }
- (BOOL)supportPriorityBand { return NO; }

/* Declined rather than claimed: no sparse textures, and a yes here would be acted on.
 *
 * Depth24Unorm_Stencil8 stays NO now that there IS a depth path, and it is not a leftover:
 * Metal's own header marks that format unavailable on this platform, the compiler library refuses it
 * by name for the same reason, and Darwin depth is Depth16Unorm, Depth32Float or
 * Depth32Float_Stencil8 -- which this device does answer for. A yes here would offer a
 * format no texture could be made of. */
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }

/*
 * Boot-arg dtvmetal_msaa=name,name: the programs told yes when they ask for four samples,
 * parsed like dtvmetal_apple2= (rw_named_here). Unset: nobody is told yes.
 */
static BOOL
rw_msaa_said_here(void)
{
	static dispatch_once_t once;
	static BOOL said;

	dispatch_once(&once, ^{ said = rw_named_here("dtvmetal_msaa=") == 1; });
	return said;
}

/*
 * One sample always, and four to the programs dtvmetal_msaa= names; two, eight and
 * everything else stay no -- the V3D does 4x MSAA and no other count (Mesa's
 * src/broadcom/common/v3d_limits.h: V3D_MAX_SAMPLES 4, and v3d_screen_is_format_supported
 * refuses every count above one that is not it).
 *
 * The reason the yes waited until now is gone. The compiler library has made multisample
 * textures and rendered into them since docs/metal.md 10.34, and the half that was missing
 * -- an application that is told four samples makes a four-sample attachment and then asks
 * for its result in a one-sample texture, MTLStoreActionMultisampleResolve or
 * MTLRenderPassColorAttachmentDescriptor.resolveTexture -- exists now: the pass records the
 * resolveTexture and endEncoding copies the attachment into it through the library's
 * rwa_texture_copy, whose blit path is Gallium's resolve (on the V3D, the tile buffer's
 * own). RenderBox draws into an attachment and asks for its resolve, and with none the
 * texture it showed held nothing (run glass21).
 *
 * The four-sample yes is given BY NAME, for the reason dtvmetal_apple2= gives its own: a
 * program that worked with one sample must not wake up one morning drawing a different
 * picture because the device answered differently. An application told four samples makes
 * four-sample attachments, resolves them and reads the result back, so a regression in a
 * program that worked with 1 sample is opt-in and not an ambush: the programs named are
 * the ones whose use of four samples has been read and is served.
 *
 * Note also that -supportsTextureSampleCount: is not a second answer to keep in step. It
 * is one instruction in _MTLDevice (0x181a17890) that tail-calls -supportsSampleCount:,
 * which _MTLDevice itself does not implement at all -- so this method is the whole of
 * both, and without it that forward would die on an unrecognized selector naming OUR
 * class (docs/metal.md 10.1's trap).
 */
- (BOOL)supportsSampleCount:(NSUInteger)count
{
	if (count == 4 && rw_msaa_said_here()) {
		RW_ONCE("supportsSampleCount: four samples yes (dtvmetal_msaa= names this "
			"program; the resolve is made at endEncoding)\n");
		return YES;
	}
	return count == 1;
}
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)type
			     pixelFormat:(NSUInteger)format
			     sampleCount:(NSUInteger)samples
{
	(void)type; (void)format; (void)samples;
	return MTLSizeMake(0, 0, 0);
}
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)type
			     pixelFormat:(NSUInteger)format
			     sampleCount:(NSUInteger)samples
			  sparsePageSize:(NSInteger)page
{
	(void)page;
	return [self sparseTileSizeWithTextureType:type pixelFormat:format sampleCount:samples];
}

/* These are bitfields of floating-point behaviours a device claims. Claiming none is the
 * honest answer while nothing has verified any of them on this hardware -- and docs/air.md
 * is precisely the document that would have to grow the evidence first. */
- (uint64_t)singleFPConfig { return 0; }
- (uint64_t)halfFPConfig   { return 0; }
- (uint64_t)doubleFPConfig { return 0; }

- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)format
{
	(void)format;
	return 16;   /* a placeholder: the real figure is per format and belongs to Mesa */
}

/* _MTLDevice returns an _MTLBinaryArchive whose add* methods fail silently against our nil
 * compiler; return our own so FailOnBinaryArchiveMiss can distinguish archives filled here.
 * After Pectin 9750be57 (MIT). */
- (id)newBinaryArchiveWithDescriptor:(id)descriptor error:(NSError **)error
{
	(void)descriptor;
	if (error != NULL) {
		*error = nil;
	}
	return [[DtvMetalBinaryArchive alloc] initWithDevice:self];
}

/*
 * Heaps are here, as accounting rather than suballocation (the file's header says what that
 * means): a heap makes ordinary buffers and textures of this device and accounts their sizes
 * against the descriptor's. The two size-and-align methods answer what the heap accounts
 * with, so an application that sizes its heap from them is never refused over arithmetic it
 * was not told about; {0,0} remains the answer for what cannot be accounted (a zero length, a
 * pixel format outside ctrace.h's table).
 */
- (id)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor
{
	DtvMetalHeap *heap;

	if (descriptor == nil || [descriptor size] == 0) {
		rw_print("a heap needs a non-zero size\n");
		return nil;
	}
	if ([descriptor type] != MTLHeapTypeAutomatic) {
		RW_AGAIN("a heap of type %lu was asked for; this driver makes automatic heaps only, "
			 "and refuses a placement heap by name\n",
			 (unsigned long)[descriptor type]);
		return nil;
	}
	heap = [[DtvMetalHeap alloc] initWithDtvDevice:self size:[descriptor size]];
	if (heap == nil) {
		return nil;
	}
	/* one line per heap made, deduplicated the way a repeated line is: a boot shows who uses
	 * heaps, with the size and the storage mode the heap answers */
	RW_AGAIN("heap of %lu bytes, storage mode %lu, cpu cache mode %lu\n",
		 (unsigned long)[heap size], (unsigned long)[heap storageMode],
		 (unsigned long)[heap cpuCacheMode]);
	if ([descriptor storageMode] != [heap storageMode] ||
	    [descriptor cpuCacheMode] != [heap cpuCacheMode]) {
		RW_ONCE("a heap was asked for storage mode %lu and cpu cache mode %lu; every allocation "
			"of this device is shared, write-combined memory, and the heap answers what its "
			"resources answer\n",
			(unsigned long)[descriptor storageMode],
			(unsigned long)[descriptor cpuCacheMode]);
	}
	return heap;
}

- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(NSUInteger)options
{
	struct rw_heap_size_and_align r;

	(void)options;   /* one kind of memory here: the size does not depend on the options */
	r = rw_heap_buffer_size_and_align(length);
	return (MTLSizeAndAlign){ (NSUInteger)r.size, (NSUInteger)r.align };
}

- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	return rw_heap_size_and_align_for_texture(descriptor);
}

/* Everything else the two protocols require and this driver has not built. Each returns the
 * API's own failure value, so a caller finds out by the rule Metal already has, rather than
 * by a selector that does not exist. */
- (id)newFence                                      { return nil; }

/*
 * OpenGL in a window (gldrawable.m). AppleMetalOpenGLRenderer sends -newGLDrawable when a context is attached to a
 * surface of the window server, and refuses the surface when it gets nil. Behind dtvgl=1, like the renderer itself.
 */
- (id)newGLDrawable
{
	static dispatch_once_t once;
	static BOOL on;

	dispatch_once(&once, ^{
		char args[1024] = "", why[256] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		on = dtv_boot_args(args, &size) == 0 &&
		    (at = strstr(args, "dtvgl=")) != NULL && at[6] == '1' && (at[7] == '\0' || at[7] == ' ');
		if (on) {
			dtv_gl_set_log(rw_gl_line);
			if (!dtv_gl_install_hooks(why, sizeof(why))) {
				rw_print("OpenGL in a window needs the accelerator's surface client: %s\n", why);
			}
		}
	});
	if (on) {
		atomic_store_explicit(&rw_gl_in_a_window, true, memory_order_relaxed);
	}
	return on ? dtv_gl_new_drawable((id<MTLDevice>)self) : nil;
}

- (int)getSurfaceMode:(uint64_t *)mode width:(uint32_t *)width height:(uint32_t *)height forId:(uint32_t)surface
{
	return dtv_gl_surface_mode(surface, mode, width, height);
}

- (id)newTextureWithSurface:(uint64_t)surface buffer:(uint64_t)buffer
{
	return dtv_gl_new_texture((id<MTLDevice>)self, (uint32_t)surface, buffer);
}

/*
 * The one method -[CAMetalLayer nextDrawable] asks of a device (docs/metal.md 10.46):
 * allocate_drawable_texture builds an ordinary MTLTextureDescriptor, sets its private
 * rotation/isDrawable/framebufferOnly/usage and sends this. The surface, its geometry and
 * every refusal live in src/drawable.m, because they answer CoreAnimation rather than
 * Metal; what is left here is the object, which has to be of this class.
 *
 * The refusal is printed rather than returned silently, and that is not a style choice:
 * CoreAnimation does not test what it gets back, so a bare nil becomes a CAMetalDrawable
 * whose -texture is nil, and the application finds out later and somewhere else.
 */
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:(void *)s plane:(NSUInteger)p
{
	char why[512] = { 0 };
	struct rwd_surface took;
	struct rwa_texture_shape shape;   /* this file's own declaration; rwd_texture_shape is the
					   * same layout under the other file's name, and the cast
					   * below is the one place the two meet */
	struct rwa_texture *texture;
	BOOL drawable = [d respondsToSelector:@selector(isDrawable)] && [d isDrawable];

	if (_mesa == NULL) {
		rw_print("a drawable's texture needs the compiler library\n");
		return nil;
	}
	if (rw_ycbcr_mode() && dtv_ycbcr_format((unsigned)[d pixelFormat]) != NULL) {
		return [[DtvMetalYCbCrTexture alloc] initWithDtvDevice:self descriptor:d surface:(IOSurfaceRef)s];
	}
	memset(&shape, 0, sizeof(shape));
	shape.pixel_format = (unsigned)[d pixelFormat];
	shape.type = (unsigned)[d textureType];
	shape.width = (unsigned)[d width];
	shape.height = (unsigned)[d height];
	shape.depth = (unsigned)[d depth];
	shape.array_length = (unsigned)[d arrayLength];
	shape.mip_levels = (unsigned)[d mipmapLevelCount];
	shape.sample_count = (unsigned)[d sampleCount];
	shape.usage = (unsigned)[d usage];
	if (rw_gpuout_mode() == 1) {
		texture = NULL;   /* drawn into a texture of ours, as with dtvgpu_import=0, and copied by the GPU */
		snprintf(why, sizeof(why), "dtvmetal_gpuout=1: the GPU copies what is drawn back into it");
	} else {
		texture = rwd_texture_for_surface(_mesa, s, p, &shape, &took, why, sizeof(why));
	}
	if (texture == NULL) {
		/*
		 * A surface the GPU cannot take as it is -- rows the Adreno cannot step by (480
		 * bytes), a format or a pitch its import refuses -- is still a picture somebody
		 * wants drawn: a texture of this driver's own with the surface's pixels copied in.
		 * What that loses is the sharing: a later change to the surface is not seen. The
		 * surfaces this happens to are icons and other pictures made once and shown.
		 */
		id copy = nil;
		struct rw_plane from;

		if ([d textureType] == MTLTextureType2D && rw_surface_plane((IOSurfaceRef)s, p, &from) &&
		    shape.width <= from.width && shape.height <= from.height) {
			copy = [self newTextureWithDescriptor:d];
		}
		if (copy != nil && [copy isKindOfClass:[DtvMetalTexture class]]) {
			/* copied now, and again while its owner is still drawing into it (-mesaTexture) */
			rw_back_wait_for_others(rw_back_key((IOSurfaceRef)s, p), copy);
			[(DtvMetalTexture *)copy copyFromSurface:(IOSurfaceRef)s plane:p];
			[(DtvMetalTexture *)copy dtvSetDrawable:drawable];
			RW_AGAIN("a surface the GPU cannot take as it is, copied instead (%s)\n", why);
			return copy;
		}
		[copy release];
		RW_AGAIN("no drawable: %s\n", why);
		return nil;
	}
	{
		DtvMetalTexture *made = [[DtvMetalTexture alloc] initWithDtvDevice:self
								  texture:texture
								    shape:&shape];
		/* The kernel took the surface (the import answered with a BO): the GPU
		 * draws into the surface itself from now on, and no copy is made. Remember
		 * it so the run's end can move the seed once the pixels are complete. */
		[made dtvSetImportedSurface:(IOSurfaceRef)s];
		[made dtvSetDrawable:drawable];
		if (rw_stats_period() != 0) {
			rw_stats_import(&rw_counters);
		}
		return made;
	}
}
- (id)newBufferWithIOSurface:(void *)surface        { (void)surface; return nil; }
/*
 * The caller's own pages, wrapped -- which needs the kernel to map them for the GPU, and it
 * cannot yet. A COPY instead: RenderBox (SwiftUI's renderer, in SpringBoard) makes its shader
 * tables this way, and a nil here was a null dereference in RB::RenderQueue::encode the moment
 * the home screen was drawn. What is lost is the sharing: a write the caller makes to its pages
 * afterwards is not seen. Tables and other constant data -- what this is used for -- never are.
 * The deallocator still runs when the buffer goes, as Metal's contract says, and not before:
 * the pages are the caller's until then.
 */

- (id)newBufferWithBytesNoCopy:(void *)bytes
			length:(NSUInteger)length
		       options:(NSUInteger)options
		   deallocator:(void (^)(void *, NSUInteger))deallocator
{
	DtvMetalBuffer *buffer = [self newBufferWithBytes:bytes length:length options:options];

	RW_ONCE("newBufferWithBytesNoCopy: the caller's pages are copied, not shared (the kernel "
		"cannot give a process's own memory to the GPU yet), and copied again when they change\n");
	if (buffer != nil) {
		[buffer followCallerBytes:bytes];
	}
	if (buffer != nil && deallocator != NULL) {
		DtvMetalDeallocNote *note = [DtvMetalDeallocNote new];

		note->_block = [deallocator copy];
		note->_bytes = bytes;
		note->_length = length;
		objc_setAssociatedObject(buffer, @selector(newBufferWithBytesNoCopy:length:options:deallocator:),
		    note, OBJC_ASSOCIATION_RETAIN);
		[note release];
	}
	return buffer;
}
- (id)newIndirectCommandBufferWithDescriptor:(id)d
			      maxCommandCount:(NSUInteger)count
				      options:(NSUInteger)options
{
	(void)d; (void)count; (void)options;
	return nil;
}
- (id)newIndirectCommandBufferWithDescriptor:(id)d
				    maxCount:(NSUInteger)count
				     options:(NSUInteger)options
{
	(void)d; (void)count; (void)options;
	return nil;
}
- (id)newIndirectComputeCommandEncoderWithBuffer:(id)b { (void)b; return nil; }
- (id)newIndirectRenderCommandEncoderWithBuffer:(id)b  { (void)b; return nil; }
- (id)newIndirectArgumentBufferLayoutWithStructType:(id)t { (void)t; return nil; }
- (id)newVisibleFunctionTableWithDescriptor:(id)d      { (void)d; return nil; }
- (id)newIntersectionFunctionTableWithDescriptor:(id)d { (void)d; return nil; }

/*
 * The last paths in the chain that would still abort.
 *
 * Asking the device whether it responds to these says yes -- they are real entries in
 * _MTLDevice's method list -- and calling one aborts, because each body is
 * [self doesNotRecognizeSelector:_cmd]. Seven methods of _MTLDevice are abstract in that
 * way (tools/metal/absmeth.py), one of them is -initWithAcceleratorPort: which this driver
 * implements, and the other six are these: ray tracing. Overriding them to decline turns the
 * last aborting paths into ordinary nil, which is what the "0 unanswered" measurement needs
 * in order to mean anything.
 */
- (id)newAccelerationStructureWithSize:(NSUInteger)size { (void)size; return nil; }
- (id)newAccelerationStructureWithSize:(NSUInteger)size resourceIndex:(NSUInteger)index
{
	(void)size; (void)index;
	return nil;
}
- (id)newAccelerationStructureWithSize:(NSUInteger)size withDescriptor:(id)descriptor
{
	(void)size; (void)descriptor;
	return nil;
}
- (id)newAccelerationStructureWithBuffer:(id)buffer offset:(NSUInteger)offset
{
	(void)buffer; (void)offset;
	return nil;
}
- (id)newAccelerationStructureWithBuffer:(id)buffer
				  offset:(NSUInteger)offset
			   resourceIndex:(NSUInteger)index
{
	(void)buffer; (void)offset; (void)index;
	return nil;
}
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)size
{
	(void)size;
	return (MTLSizeAndAlign){ 0, 0 };
}

- (BOOL)metalAssertionsEnabled { return _assertions; }
- (void)setMetalAssertionsEnabled:(BOOL)enabled { _assertions = enabled; }

/* Without this the device inherits _MTLDevice's own answer, which is "Apple GPU" -- true of
 * the code and false of the hardware. The name is Mesa's renderer string for this chip
 * (docs/air.md: `Adreno 7c+ Gen 3, chip 0x06030500`) where the chip is known, and the identifier is
 * asked of the kernel rather than written down, so a different phone says something different.
 * Nothing in Metal's registration reads this; a person reading a log does. */
/*
 * What MetalPerformanceShaders recognises a GPU by. MPSDevice::GetMPSDevice (MPSCore) maps a known
 * Apple GPU to its own device class and otherwise asserts "Failed to get MPSDevice" -- which killed
 * SpringBoard at its first Gaussian blur (the Siri sphere) -- unless -productName is
 * "Paravirtual device": then it makes an MPSParavirtDevice, the generic one Apple uses for a
 * virtual machine's GPU, which runs its kernels as ordinary Metal compute pipelines. That is what
 * this driver can give it.
 */
- (NSString *)productName
{
	return @"Paravirtual device";
}

/* ... and the one question MPSParavirtDevice -initWithDevice: (MPSCore) asks of such a device before
 * anything else: it looks up "hostSupportsFamily:" and asserts "Virtual device doesn't support
 * supportsFamily" when the device does not answer it. In a virtual machine it is the host GPU's
 * family; here the host is this GPU, so the answer is this device's own. */
- (BOOL)hostSupportsFamily:(MTLGPUFamily)family
{
	return [self supportsFamily:family];
}

- (NSString *)name
{
	if (_mesa != NULL && mesa.device_name != NULL) {
		const char *dev = MESA(device_name, _mesa);

		if (dev != NULL && dev[0] != '\0') {
			return [NSString stringWithUTF8String:dev];
		}
	}
	return @"DarwinTV V3D (no GPU library)";
}

/*
 * The answer that could not be "nothing", and the first place in this driver where that is
 * true. logs/210311-run.log is backboardd dying every ten seconds on
 *
 *   signal 11 at 0x10, pc 0x181a3ca3c, called from 0x18847f6dc
 *
 * which is MTLPipelineLibraryBuilder::newLibraryWithFile + 836, reached from
 * CA::OGL::new_metal_context + 1808 -- QuartzCore asking this device for the precompiled
 * pipelines of its own default.pipelinelib. Nothing of ours is on that stack:
 * -[_MTLDevice newPipelineLibraryWithFilePath:error:] is three instructions (0x181a3d9b0,
 * `mov x1, x0; ldr x0, [x0, #0x180]; b`) that hand the device and its own builder ivar to
 * Apple's C++, which gets as far as parsing pipelines.desc out of the image and then asks us
 * one question. The three instructions that matter:
 *
 *   0x181a3c9ec  objc_opt_respondsToSelector(device, "targetDeviceInfo")   -> YES
 *   0x181a3c9f8  objc_msgSend$targetDeviceInfo                             -> NULL
 *   0x181a3ca3c  ldr x8, [x23, #0x10]                                      -> 0x10
 *
 * Both halves of that are Apple's. `_MTLDevice` HAS an entry for -targetDeviceInfo and its
 * body is `mov x0, #0; ret` (0x181aa8d98 -- tools/metal/absmeth.py calls that a nil-stub),
 * so the runtime answers the question YES on our behalf and the pointer is NULL; and the
 * caller treats a YES as a promise and dereferences what comes back. Declining is therefore
 * not on the table: returning nil IS what crashes, and the only way to make the runtime say
 * NO would be to lie in -respondsToSelector:, which would also lie to every caller that
 * does not ask first. Of the eight objc_opt_respondsToSelector sites in all of
 * Metal.framework this is the only one whose answer is a raw pointer rather than a scalar or
 * an object -- the other seven ask about -shaderDebugInfoCaching, -maximumComputeSubstreams
 * (twice), -presentWithOptions: (twice), -boolValue and one selector held in a register.
 *
 * The shape can recur, and the population is counted rather than feared: of `_MTLDevice`'s
 * 522 instance methods 74 are nil-stubs, and 14 of those are declared to return a raw
 * pointer (absmeth.py joined to protometh.py by implementation address). Thirteen of the
 * fourteen are the pipeline-cache key family -- `*FunctionKeyWith...:keySize:` and
 * `get*FunctionId:compilerOptions:compilerOptionsSize:` -- which is reached only once a
 * pipeline cache actually holds something; this is the fourteenth, and the first one
 * anything asked for.
 *
 * So the struct is real, and its contents are the ones Apple's own code writes in the branch
 * it takes for a device that does not respond (0x181a3ca04): zero, zero, and the device's
 * -name with the spaces removed. Its shape is known twice over, from two sources that agree
 * -- that branch, which builds one on its own stack, and the type MTLDeviceSPI records for
 * this method, `r^{MTLTargetDeviceArch=QI*}16@0:8`. Each field by its reader:
 *
 *   +0x00  nobody on this path reads it, and Apple's branch writes 0.
 *   +0x08  read by -[_MTLPipelineCache initWithFilePath:readOnly:deviceInfo:] (0x181a3b720),
 *          which pairs it with 1 into an MTLCompilerCache::Version for
 *          MTLCompilerCache::createPipelineDataCache. That version decides whether a cache
 *          FILE is stale; this cache is opened read-only (w3=1 at 0x181a3ca64) over a file
 *          no image here has, so there is nothing for it to invalidate, and 0 is the number
 *          Apple's own branch uses. It becomes a real question the day this driver WRITES a
 *          pipeline cache, and not before.
 *   +0x10  formatted into "%s/pipelines.%s" (0x181a3ca48) -- the per-GPU cache file inside
 *          QuartzCore.framework/default.pipelinelib. It must be a C string and not NULL:
 *          Metal's second cache, the one for `functions`, it builds with a zeroed struct and
 *          an EMPTY name itself (0x181a3ca7c), which is the measurement that says a zeroed
 *          struct is acceptable to _MTLPipelineCache.
 *
 * What this buys is a refusal with a reason instead of a crash, and the refusal is the
 * honest one: that image ships `functions` and `pipelines.desc` and no pipelines.* for any
 * GPU at all (not even the A11 this phone was born with), so the cache comes back nil,
 * Metal fills the NSError with "Could not open pipeline cache file: %s" (code 6,
 * 0x181a3cb2c), and QuartzCore logs "Metal failed to load pipeline library: %s" and carries
 * on -- 0x18847f6f0 is a `cbnz`, not an assert. Nothing is lost by it: a precompiled
 * pipeline in that cache would be A11 machine code, which this driver could not run anyway.
 * The pipelines CoreAnimation needs get compiled the ordinary way, through
 * -newRenderPipelineStateWithDescriptor: and AIR.
 */
/*
 * Darwin 26's Metal asks this in the place where 16.5 asked -targetDeviceInfo: +[MTLLoader
 * sliceIDForDevice:legacyDriverVersion:airntDriverVersion:] sends -targetDeviceArchitecture and
 * asserts "Target device architecture is nil" when it gets nil -- the first thing backboardd's
 * CoreAnimation did with this device, 117 ms into its life. The answer is Metal's own
 * MTLTargetDeviceArchitecture, of which the loader reads cpuType and subType (the slice of a
 * binary archive to take), driverVersion and versionCombined. A cpu type of 0 is no Apple GPU's,
 * so every precompiled slice misses and pipelines are compiled from their AIR, as this driver
 * does anyway (see -targetDeviceInfo below for the same reasoning on 16.5).
 */
- (id)targetDeviceArchitecture
{
	if (_architecture == nil) {
		Class arch = NSClassFromString(@"MTLTargetDeviceArchitecture");
		id a = arch != Nil ? [[arch alloc] init] : nil;

		if (a != nil) {
			if ([a respondsToSelector:@selector(setCpuType:)]) {
				((void (*)(id, SEL, uint32_t))objc_msgSend)(a, @selector(setCpuType:), 0);
			}
			if ([a respondsToSelector:@selector(setSubType:)]) {
				((void (*)(id, SEL, uint32_t))objc_msgSend)(a, @selector(setSubType:), 0);
			}
			if ([a respondsToSelector:@selector(setDriverVersion:)]) {
				((void (*)(id, SEL, uint64_t))objc_msgSend)(a, @selector(setDriverVersion:), 0);
			}
		}
		_architecture = a;
		rw_print("targetDeviceArchitecture answers %s (cpu type 0: no precompiled slice is this device's)\n",
		         a != nil ? "a MTLTargetDeviceArchitecture" : "NIL: Metal has no such class here");
	}
	return _architecture;
}

- (const struct MTLTargetDeviceArch *)targetDeviceInfo
{
	/* The whole point of this method is that a NULL here is fatal, so it must not depend on
	 * an initialiser having run: an object built with plain -init rather than Metal's
	 * -initWithAcceleratorPort: has a zeroed ivar, and an empty name is what Apple's own
	 * second cache passes for itself anyway. The array is zeroed by the runtime, so it
	 * already spells "". */
	if (_target.name == NULL) {
		_target.name = _targetName;
	}
	RW_ONCE("Metal asked for targetDeviceInfo (pipelines.%s); it is answered "
		"with a real struct because Apple's own answer here is a NULL this driver does "
		"not get to decline\n", _target.name);
	return &_target;
}

/* The two buffer entry points of MTLDevice that nothing in the chain answers. Anything
 * Metal would ask about storage modes is answered by the buffer itself. */
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options
{
	/* every allocation here is CPU-visible, whatever was asked for */
	DtvMetalBuffer *buffer = [[DtvMetalBuffer alloc] initWithDevice:self length:length];

	[buffer dtvAskedFor:options];
	return buffer;
}

- (id)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(NSUInteger)options
{
	DtvMetalBuffer *buffer = [self newBufferWithLength:length options:options];

	if (buffer != nil && bytes != NULL && [buffer dtvContents] != NULL) {
		memcpy([buffer dtvContents], bytes, length);
	}
	return buffer;
}

/*
 * The bytes a program gives an encoder instead of a buffer (-setBytes: and its two neighbours),
 * as a place in a buffer: *offset is where. OpenGL over Metal gives four of them to a compute
 * kernel before each draw of quads, up to 2,048 draws a command buffer, and a buffer each took
 * every BO handle of the process (Grapher, m27-hw-109: 7,990 of 8,190, half of them for four
 * bytes). So a process that draws with OpenGL into a window has them side by side in blocks of
 * 64 KB; the draws and dispatches keep a block alive, and no byte is written twice. Any other
 * process has a buffer each, as before. Autoreleased; nil when there is no memory.
 */
- (id)dtvBufferForBytes:(const void *)bytes length:(NSUInteger)length offset:(NSUInteger *)offset
{
	enum { kBlock = 65536, kAlign = 256 };
	static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
	static DtvMetalBuffer *block;
	static DtvMetalDevice *owner;
	static NSUInteger used;
	id buffer = nil;

	*offset = 0;
	if (!atomic_load_explicit(&rw_gl_in_a_window, memory_order_relaxed) || bytes == NULL ||
	    length == 0 || length > kBlock / 16) {
		return [[self newBufferWithBytes:bytes length:length options:0] autorelease];
	}
	os_unfair_lock_lock(&lock);
	if (block == nil || owner != self || used + length > kBlock) {
		[block release];
		block = [self newBufferWithLength:kBlock options:0];
		owner = self;
		used = 0;
	}
	if (block != nil && [block dtvContents] != NULL) {
		memcpy((uint8_t *)[block dtvContents] + used, bytes, length);
		*offset = used;
		used += (length + kAlign - 1) & ~(NSUInteger)(kAlign - 1);
		buffer = [[block retain] autorelease];
	}
	os_unfair_lock_unlock(&lock);
	return buffer;
}

/* Profile 0's own table says maxVertexAmplificationCount is 1, so anything above one is
 * not supported, and saying otherwise would be a lie Metal would act on. */
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count
{
	return count <= 1;
}

/* No rasterization rate maps: every pass is rasterised at one rate, and the compiler library takes a
 * shader's map_screen_to_physical_coordinates as the coordinate it was given (air_intrinsics.c). */
- (BOOL)supportsRasterizationRateMapWithLayerCount:(NSUInteger)count
{
	(void)count;
	return NO;
}

- (id)newRasterizationRateMapWithDescriptor:(id)descriptor
{
	(void)descriptor;
	return nil;
}

@end

/*
 * What the library made and nothing names any more, destroyed without waiting. Destroying takes the context's lock, which a
 * command buffer holds for its whole run: with dtvmetal_async the window server's main thread released its command buffers
 * while the next one ran, and waited 36% of its time for the lock in -[DtvMetalBuffer dealloc] (m27-hw-25). So when the
 * lock is taken the object is put down here, and the thread that has the lock destroys it at the end of its run.
 */
enum rw_kind { RW_A_BUFFER, RW_A_TEXTURE, RW_A_SAMPLER, RW_A_DEPTH_STENCIL };
static struct rw_left {
	enum rw_kind kind;
	void *object;
} *rw_left;
static unsigned rw_left_count, rw_left_room;
static pthread_mutex_t rw_left_lock = PTHREAD_MUTEX_INITIALIZER;

/* With the context's lock held. */
static void
rw_destroy_now(enum rw_kind kind, void *object)
{
	switch (kind) {
	case RW_A_BUFFER:        mesa.buffer_destroy(object); break;
	case RW_A_TEXTURE:       mesa.texture_destroy(object); break;
	case RW_A_SAMPLER:       mesa.sampler_destroy(object); break;
	case RW_A_DEPTH_STENCIL: mesa.depth_stencil_destroy(object); break;
	}
}

/* With the context's lock held, and no command buffer half way. */
static void
rw_destroy_left(void)
{
	struct rw_left *left;
	unsigned count;

	pthread_mutex_lock(&rw_left_lock);
	left = rw_left;
	count = rw_left_count;
	rw_left = NULL;
	rw_left_count = rw_left_room = 0;
	pthread_mutex_unlock(&rw_left_lock);
	for (unsigned i = 0; i < count; i++) {
		rw_destroy_now(left[i].kind, left[i].object);
	}
	free(left);
}

static void
rw_destroy(enum rw_kind kind, void *object)
{
	BOOL put = NO;

	pthread_once(&rw_pipe_once, rw_pipe_init);
	/* (the lock is recursive: a run that releases one of its own objects has it already, and leaves it for its end) */
	if (rw_this_run == 0 && pthread_mutex_trylock(&rw_pipe_lock) == 0) {
		rw_destroy_left();
		rw_destroy_now(kind, object);
		rw_pipe_leave();
		return;
	}
	pthread_mutex_lock(&rw_left_lock);
	if (rw_left_count == rw_left_room) {
		unsigned room = rw_left_room != 0 ? rw_left_room * 2 : 64;
		struct rw_left *more = realloc(rw_left, room * sizeof(*more));

		if (more != NULL) {
			rw_left = more;
			rw_left_room = room;
		}
	}
	if (rw_left_count < rw_left_room) {
		rw_left[rw_left_count++] = (struct rw_left){ kind, object };
		put = YES;
	}
	pthread_mutex_unlock(&rw_left_lock);
	if (!put) {
		rw_pipe_enter();
		rw_destroy_now(kind, object);
		rw_pipe_leave();
	}
}

@implementation DtvMetalHeap

+ (void)load
{
	/* The way the buffer declares MTLBuffer and the texture MTLTexture: the conformance is
	 * what an application's conformsToProtocol: reads. Apple's own _MTLHeap does not declare
	 * it either (measured on macOS 27.2: class_conformsToProtocol answers NO) -- the concrete
	 * driver classes do -- so declaring it here tells the same truth. */
	Protocol *p = objc_getProtocol("MTLHeap");

	if (p != NULL && !class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
		rw_print("class_addProtocol(MTLHeap) refused\n");
	}
}

- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device size:(NSUInteger)size
{
	self = [super init];
	if (self == nil) {
		return nil;
	}
	_owner = device;
	_lock = OS_UNFAIR_LOCK_INIT;
	rw_heap_account_init(&_account, size);
	return self;
}

- (void)dealloc
{
	rw_heap_account_destroy(&_account);
	[super dealloc];
}

- (BOOL)dtvTake:(NSUInteger)size align:(NSUInteger)align offset:(NSUInteger *)offset
{
	uint64_t at = 0;
	bool ok;

	os_unfair_lock_lock(&_lock);
	ok = rw_heap_account_take(&_account, size, align, &at);
	os_unfair_lock_unlock(&_lock);
	if (ok) {
		*offset = (NSUInteger)at;
	}
	return ok ? YES : NO;
}

- (void)dtvGiveBack:(NSUInteger)offset size:(NSUInteger)size
{
	os_unfair_lock_lock(&_lock);
	rw_heap_account_give_back(&_account, offset, size);
	os_unfair_lock_unlock(&_lock);
}

- (id)device           { return _owner; }
/* the page-rounded size; immutable after -init, so it is read without the lock */
- (NSUInteger)size     { return (NSUInteger)_account.size; }
- (NSUInteger)usedSize
{
	NSUInteger used;

	os_unfair_lock_lock(&_lock);
	used = (NSUInteger)_account.used;
	os_unfair_lock_unlock(&_lock);
	return used;
}

/* The heap reserves no backing store of its own -- every resource made from it is an ordinary
 * allocation of this device -- so what is "currently allocated" is what live resources hold. */
- (NSUInteger)currentAllocatedSize { return [self usedSize]; }

/* The same answers the buffer and the texture give: every allocation of this device is one
 * kind of memory -- shared, write-combined, hazard-untracked -- and a heap's resources are
 * ordinary allocations of it, so the heap answers what they answer rather than what the
 * descriptor asked for (the ask is logged at creation when it differs). */
- (NSUInteger)storageMode        { return 0; }   /* MTLStorageModeShared */
- (NSUInteger)cpuCacheMode       { return 1; }   /* MTLCPUCacheModeWriteCombined */
- (NSUInteger)hazardTrackingMode { return 0; }   /* MTLHazardTrackingModeDefault */
- (NSUInteger)resourceOptions    { return 0; }
/* automatic only: a placement heap is refused by name at creation, so this never answers other */
- (NSUInteger)type               { return 0; }   /* MTLHeapTypeAutomatic */
/* <MTLAllocation> (macOS 15+): the heap's whole accounted size */
- (NSUInteger)allocatedSize      { return [self size]; }

- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment
{
	uint64_t best;

	os_unfair_lock_lock(&_lock);
	best = rw_heap_account_max_available(&_account, alignment);
	os_unfair_lock_unlock(&_lock);
	return (NSUInteger)best;
}

/* MTLPurgeableStateNonVolatile (2), for the buffer's own reason: this memory is held from
 * creation to destruction, so there is no volatile state to change or report. */
- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2; }

- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options
{
	struct rw_heap_size_and_align r = rw_heap_buffer_size_and_align(length);
	NSUInteger offset = 0;
	id buffer;

	if (r.size == 0 ||
	    ![self dtvTake:(NSUInteger)r.size align:(NSUInteger)r.align offset:&offset]) {
		RW_AGAIN("a buffer of %lu bytes does not fit what is left of a heap of %lu bytes\n",
			 (unsigned long)length, (unsigned long)[self size]);
		return nil;
	}
	/* an ordinary buffer of this device, made by the device's own entry point */
	buffer = [_owner newBufferWithLength:length options:options];
	if (buffer == nil) {
		[self dtvGiveBack:offset size:(NSUInteger)r.size];
		return nil;
	}
	[buffer dtvSetHeap:self offset:offset size:(NSUInteger)r.size];
	return buffer;
}

/* Placement heaps are refused by name at creation, so the offset: variants -- which
 * MTLHeap's contract restricts to placement heaps -- answer the same refusal rather than
 * leaving the selector unanswered (an unrecognized selector is terminate()). */
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options offset:(NSUInteger)offset
{
	(void)length; (void)options; (void)offset;
	RW_ONCE("a buffer at an offset in a heap was asked for; offsets belong to placement heaps, "
		"which this driver refuses by name\n");
	return nil;
}

- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	MTLSizeAndAlign r = rw_heap_size_and_align_for_texture(descriptor);
	NSUInteger offset = 0;
	id texture;

	if (r.size == 0) {
		RW_ONCE("a texture from a heap was asked for in a pixel format this driver does not "
			"account (the table is ctrace.h's); refused by name\n");
		return nil;
	}
	if (![self dtvTake:r.size align:r.align offset:&offset]) {
		RW_AGAIN("a texture of %lu bytes does not fit what is left of a heap of %lu bytes\n",
			 (unsigned long)r.size, (unsigned long)[self size]);
		return nil;
	}
	texture = [_owner newTextureWithDescriptor:descriptor];
	if (texture == nil) {
		[self dtvGiveBack:offset size:r.size];
		return nil;
	}
	[texture dtvSetHeap:self offset:offset size:r.size];
	return texture;
}

- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset
{
	(void)descriptor; (void)offset;
	RW_ONCE("a texture at an offset in a heap was asked for; offsets belong to placement heaps, "
		"which this driver refuses by name\n");
	return nil;
}

- (id)dtvRefuseAccelerationStructure
{
	RW_ONCE("an acceleration structure from a heap was asked for; this driver refuses "
		"acceleration structures by name, as the device does\n");
	return nil;
}

- (id)newAccelerationStructureWithSize:(NSUInteger)size
{
	(void)size;
	return [self dtvRefuseAccelerationStructure];
}

- (id)newAccelerationStructureWithSize:(NSUInteger)size offset:(NSUInteger)offset
{
	(void)size; (void)offset;
	return [self dtvRefuseAccelerationStructure];
}

- (id)newAccelerationStructureWithDescriptor:(id)descriptor
{
	(void)descriptor;
	return [self dtvRefuseAccelerationStructure];
}

- (id)newAccelerationStructureWithDescriptor:(id)descriptor offset:(NSUInteger)offset
{
	(void)descriptor; (void)offset;
	return [self dtvRefuseAccelerationStructure];
}

@end

/*
 * The buffers of this process that hold a GPU handle. The kernel has 8,190 of them for every process
 * together, and OpenGL's renderer has a 4 KB buffer for each glBegin/glEnd of quads: Grapher's torus, 4,096
 * draws a frame, took every handle within a second, and the window server fell at its next allocation
 * (m27-hw-109, m27-hw-110). The renderer uses a buffer again once the GPU is done with it (-storageMode
 * says which pool it is found in). So a process that draws with OpenGL and has RW_GL_BUFFERS already
 * waits, before it is given a new one, for what it has committed to run and go back to the pool.
 */
enum { RW_GL_BUFFERS = 1536 };
/* What one program may hold: at this many it is refused a buffer, so that the window server, whose own
 * next allocation has nobody to refuse it to, still finds a handle. */
enum { RW_PROGRAM_BUFFERS = 6656 };
static _Atomic int rw_live_buffers;
static _Atomic unsigned rw_gl_waits;

static void
rw_gl_wait_for_buffers(void)
{
	if (atomic_load_explicit(&rw_gl_in_a_window, memory_order_relaxed) && rw_this_run == 0 &&
	    atomic_load(&rw_live_buffers) >= RW_GL_BUFFERS && !rw_runs_done()) {
		int held = atomic_load(&rw_live_buffers);
		unsigned n = atomic_fetch_add(&rw_gl_waits, 1) + 1;

		rw_runs_wait();
		if ((n & (n - 1)) == 0) {
			rw_print("OpenGL: a new buffer besides %d waited for the GPU (time %u)\n", held, n);
		}
	}
}

/* -[DtvMetalBuffer dtvWaitForGPU:] of whatever is bound, before a read */
static void
rw_wait_to_read(id buffer)
{
	if ([buffer isKindOfClass:[DtvMetalBuffer class]]) {
		[(DtvMetalBuffer *)buffer dtvWaitForGPU:NO];
	}
}

@implementation DtvMetalBuffer

+ (void)load
{
	Protocol *p = objc_getProtocol("MTLBuffer");

	if (p != NULL && !class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
		rw_print("class_addProtocol(MTLBuffer) refused\n");
	}
}

- (instancetype)initWithDevice:(DtvMetalDevice *)device
			length:(NSUInteger)length
{
	self = [super init];
	if (self == nil) {
		return nil;
	}
	if (length == 0) {
		rw_print("refusing zero-length buffer allocation\n");
		[self release];
		return nil;
	}

	/*
	 * All buffers come from libdtv-air.dylib (rwa_buffer_create). Unlike HakiOS,
	 * DarwinTV has no kernel msm GEM fallback (kMsmGemNew) here: if the library
	 * is unavailable, refuse with a clear log line.
	 */
	if (mesa_available() && [device mesaDevice] != NULL) {
		char why[256] = { 0 };

		rw_gl_wait_for_buffers();
		if (atomic_load(&rw_live_buffers) < RW_PROGRAM_BUFFERS ||
		    strcmp(getprogname(), "WindowServer") == 0) {
			_mesa = MESA(buffer_create, [device mesaDevice], length, why, sizeof(why));
		} else {
			strlcpy(why, "this program holds its share of the GPU's handles", sizeof(why));
		}
		if (_mesa == NULL) {
			rw_print("Mesa would not allocate %lu bytes, with %d buffers held: %s\n",
			         (unsigned long)length, atomic_load(&rw_live_buffers), why);
			[self release];
			return nil;
		}
		atomic_fetch_add(&rw_live_buffers, 1);
		_owner = device;
		_length = length;
		_contents = MESA(buffer_map, _mesa);
		return self;
	}
	rw_print("refusing buffer of %lu bytes: libdtv-air.dylib is unavailable (no kernel GEM fallback)\n",
	         (unsigned long)length);
	[self release];
	return nil;
}

/* Made from a heap: the heap is retained (it never retains its resources, so there is no
 * cycle), and its -dealloc gives the accounted space back. */
- (void)dtvSetHeap:(DtvMetalHeap *)heap offset:(NSUInteger)offset size:(NSUInteger)size
{
	_heap = [heap retain];
	_heapOffset = offset;
	_heapSize = size;
}

/* The check sum of memory that is mapped uncached for the processor, a buffer's own: copied out by blocks, which memcpy
 * reads 32 bytes at a time, where each word read alone is a trip to the memory. */
static uint64_t
rw_bytes_hash_slow(const uint8_t *bytes, size_t length)
{
	uint64_t block[512], h = 1469598103934665603ull;

	for (size_t x = 0; x < length; x += sizeof(block)) {
		h = (h ^ rw_pages_hash(memcpy(block, bytes + x, MIN(sizeof(block), length - x)),
		                           MIN(sizeof(block), length - x))) * 1099511628211ull;
	}
	return h;
}

- (void)followCallerBytes:(const void *)bytes
{
	_callerBytes = bytes;
	_callerHash = bytes != NULL ? rw_pages_hash(bytes, _length) : 0;
	_callerEpoch = rw_commit_epoch;
}

/*
 * The buffer as the GPU is to read it. A no-copy buffer is a copy of its caller's pages (the kernel
 * cannot give them to the GPU), and Metal's contract is that the GPU sees what the caller writes to
 * them: so once a command buffer, the pages are looked at again and copied in when they changed.
 * CoreAnimation writes the lock screen's wallpaper colours into one after making it: copied once,
 * the ground of Stripe Yellow came out black. A write the GPU made to the copy is kept as long as
 * the caller's pages have not changed since.
 */
- (struct rwa_buffer *)mesaBuffer
{
	[self dtvLookAtCaller];
	/* whoever asks binds it, and the GPU may write what it is bound to */
	(void)__atomic_add_fetch(&_changes, 1, __ATOMIC_RELEASE);
	return _mesa;
}

/*
 * Before the processor reads this buffer's bytes, or writes them (`write`), inside a command buffer's run: the GPU
 * may still have to write them (or read them), the dispatches before no longer being waited for one by one
 * (rwa_buffer_wait). Without that function the library has waited already.
 */
- (void)dtvWaitForGPU:(BOOL)write
{
	if (_mesa != NULL && mesa.buffer_wait != NULL) {
		MESA_VOID(buffer_wait, _mesa, write);
	}
}

/* What a -commit took of the caller's pages, copied in by the first use after it. */
- (void)dtvPutTaken
{
	void *taken = __atomic_exchange_n(&_taken, NULL, __ATOMIC_ACQ_REL);

	if (taken != NULL) {
		[self dtvPutBytes:taken];
		free(taken);
	}
}

- (void)dtvPutBytes:(const void *)bytes
{
	rw_pipe_enter();
	[self dtvWaitForGPU:YES];
	memcpy(_contents, bytes, _length);
	rw_pipe_leave();
	(void)__atomic_add_fetch(&_changes, 1, __ATOMIC_RELEASE);
}

- (void)dtvLookAtCaller
{
	[self dtvPutTaken];
	/* never on the submission thread: -commit took them (-dtvTakeCallerBytes) */
	if (_callerEpoch != rw_commit_epoch && !rw_on_submission_thread) {
		[self dtvTakeCallerBytes];
	}
}

- (void *)dtvContents      { return _contents; }
- (unsigned)dtvChanges     { return __atomic_load_n(&_changes, __ATOMIC_ACQUIRE); }
/* Only a no-copy buffer can have had its bytes written by us alone: the program of any other got them from -contents. */
- (BOOL)dtvContentsGiven   { return _contentsGiven || _callerBytes == NULL; }

/*
 * The caller's pages, copied in if they changed. They are the caller's: CoreAnimation gives them back to the
 * system when it thinks the GPU is done with them. With dtvmetal_async the work runs after -commit has
 * returned, and reading them there was reading memory that was gone (WindowServer, signal 11, one boot in
 * five: m27-hw-2, logs/uart_20261219-160121.log). So -commit takes them, on its caller's thread, and the
 * submission thread reads this buffer's own copy only.
 */
- (void)dtvTakeCallerBytesForCommit:(unsigned)commit
{
	if (_takenAtCommit != commit) {   /* a buffer is named by many draws of one command buffer */
		_takenAtCommit = commit;
		[self dtvTakeCallerBytesLater:YES];
	}
}

- (void)dtvTakeCallerBytes { [self dtvTakeCallerBytesLater:NO]; }

/*
 * `later`: not into the buffer, which the GPU may be reading for the command buffers before, but beside it, until
 * the run that reads it. To wait for them here would be to wait for the context, which the submission thread holds
 * for a whole run: the window server's main thread did that for 36% of its time once (m27-hw-25).
 */
- (void)dtvTakeCallerBytesLater:(BOOL)later
{
	if (_callerBytes == NULL || _contents == NULL) {
		return;
	}
	uint64_t h = rw_pages_hash(_callerBytes, _length);
	void *bytes = NULL;

	_callerEpoch = rw_commit_epoch;
	if (h == _callerHash) {
		return;
	}
	_callerHash = h;
	if (later && (bytes = malloc(_length)) != NULL) {
		memcpy(bytes, _callerBytes, _length);
	}
	/* (what an earlier -commit took is older) */
	free(__atomic_exchange_n(&_taken, bytes, __ATOMIC_ACQ_REL));
	if (bytes == NULL) {
		[self dtvPutBytes:_callerBytes];
	}
}

- (void)dealloc
{
	if (_heap != nil) {
		/* the space comes back when the resource is released, as MTLHeap's contract says,
		 * if -makeAliasable has not given it back before */
		[self makeAliasable];
		[_heap release];
	}
	if (_mesa != NULL) {
		atomic_fetch_sub(&rw_live_buffers, 1);
		rw_destroy(RW_A_BUFFER, _mesa);
	}
	free(_taken);
	[super dealloc];
}

- (void *)contents
{
	if (_callerBytes != NULL && !_contentsGiven) {
		RW_ONCE("a no-copy buffer's -contents is given out: the textures over it look at it once a command buffer\n");
	}
	_contentsGiven = YES;
	return _contents;
}
- (NSUInteger)length        { return _length; }
- (id)device                { return _owner; }
- (uint64_t)gpuAddress      { return 0; }
- (NSUInteger)allocatedSize { return _length; }

/* The memory is write-combined and the GPU reads it through no cache of ours, so there is
 * nothing to push out; saying so is not the same as doing nothing by accident. */
- (void)didModifyRange:(NSRange)range    { (void)range; }
/* the caller's pages are looked at again at the next -mesaBuffer, even in the command buffer that last looked
 * (-[DtvMetalTexture didModifyData]: the processor wrote a client storage texture's memory) */
- (void)dtvCallerBytesModified          { _callerEpoch = rw_commit_epoch - 1; }

/* What was asked for does not change what was given: every allocation here is one kind of
 * memory, and the honest answer is the kind it is. */
- (NSUInteger)cpuCacheMode       { return 1; }   /* MTLCPUCacheModeWriteCombined */
- (NSUInteger)resourceOptions    { return 0; }
- (NSUInteger)hazardTrackingMode { return 0; }   /* MTLHazardTrackingModeDefault */

/* But for OpenGL's renderer, which reads -storageMode to know which of its two pools a buffer goes
 * back to when the GPU is done with it (releaseBufferResourceToFreePool): told "shared" of the ones
 * it had asked for private, it filled the pool it never takes those from, and made a new buffer for
 * every draw of quads until no GPU handle was left (Grapher, m27-hw-111). It is told what it asked. */
- (void)dtvAskedFor:(NSUInteger)options { _askedPrivate = ((options >> 4) & 15) == 2; }
- (NSUInteger)storageMode
{
	return _askedPrivate && atomic_load_explicit(&rw_gl_in_a_window, memory_order_relaxed) ?
	    2 /* MTLStorageModePrivate */ : 0 /* MTLStorageModeShared */;
}

/* MTLPurgeableStateNonVolatile (2), whatever was asked for, and that is the answer and not
 * a refusal: this memory is never volatile -- the kernel holds it from kMsmGemNew to
 * kDrmGemClose -- so there is no state for a caller to change and none to report but this
 * one. (Zero, which this used to answer, is not an MTLPurgeableState at all, and Metal has
 * a path that then believes the resource was purged: see -addPurgedResource: on the command
 * buffer.) */
- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2; }
- (id)heap                      { return _heap; }
- (NSUInteger)heapOffset        { return _heapOffset; }
- (BOOL)isAliasable             { return atomic_load(&_aliasable); }
/* The heap may give this space again, at once, while this resource is still there: RenderBox
 * (SwiftUI's drawing) does it with every picture it has read for the last time, and sizes its
 * heaps for it. Measured on macOS 27.0.1: the used size goes down here and not a second time
 * when the resource is released, and a resource that no heap made stays not aliasable. */
- (void)makeAliasable
{
	if (_heap != nil && !atomic_exchange(&_aliasable, true)) {
		[_heap dtvGiveBack:_heapOffset size:_heapSize];
	}
}

/*
 * What <MTLResourceSPI> and <MTLBuffer> require and nothing in this chain answered: ten
 * methods, every one of them an abort in whatever daemon asked first. They are answers, and
 * most of them are true rather than evasive -- which is the point of counting what a
 * protocol demands instead of what our own tests happen to send.
 *
 * Aliasing: nothing here aliases anything. Every buffer is its own GEM allocation (or its
 * own Mesa allocation) -- a heap accounts sizes but shares no memory, also after
 * -makeAliasable -- so "does this overlap that" is NO for every pair, for certain.
 *
 * Completion: by default this driver's -commit runs the recorded work, and nothing hands a
 * resource back to a caller before the submission it was part of has been made: YES and a
 * return are the honest pair. With dtvmetal_async the work runs after -commit, and a
 * resource is done with when no committed buffer is left to run (rw_runs_done): which ones a
 * buffer uses is not kept, so it may be said later than it is true, and never sooner.
 */
- (BOOL)doesAliasResource:(id)resource { (void)resource; return NO; }
- (BOOL)doesAliasAnyResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return NO;
}
- (BOOL)doesAliasAllResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return NO;
}
- (BOOL)isComplete        { return rw_runs_done(); }
- (void)waitUntilComplete { rw_runs_wait(); }
- (BOOL)isPurgeable       { return NO; }
/* Protected (DRM) memory is a kernel capability this port does not have; zero is "none of
 * the protection options", which is what this memory has. */
- (NSUInteger)protectionOptions { return 0; }
/* The options before the device filtered them: the device filters nothing, so this is the
 * same answer -resourceOptions gives. */
- (NSUInteger)unfilteredResourceOptions { return [self resourceOptions]; }
/* Whose allocation this is for the kernel's accounting. We do not tell the kernel, so the
 * only true answer is this process, and a setter that remembers what it was told. */
- (int)responsibleProcess
{
	return _responsibleProcess != 0 ? _responsibleProcess : getpid();
}
- (void)setResponsibleProcess:(int)pid { _responsibleProcess = pid; }
/*
 * A texture laid over this buffer's memory. Textures exist now -- the comment here used to say
 * they did not -- but the contract still has no call that lays one over a buffer we already own,
 * so this is nil with a reason rather than nil with a stale excuse.
 */
- (id)newTextureWithDescriptor:(id)descriptor offset:(NSUInteger)offset
		   bytesPerRow:(NSUInteger)bytesPerRow
{
	/*
	 * A texture laid over this buffer, which the contract has no call for: a texture of the device's
	 * own instead, the buffer's bytes copied in now and again whenever they have changed, and what the
	 * GPU draws into it written back (-[DtvMetalTexture copyFromBuffer:...], the way a surface the
	 * GPU cannot take is served). backboardd asks for one at its first frames under QEMU, and had nil.
	 */
	NSUInteger height = [descriptor height] ? [descriptor height] : 1;

	if (_contents == NULL || bytesPerRow == 0 || [descriptor textureType] != MTLTextureType2D ||
	    offset + bytesPerRow * (height - 1) > _length) {
		RW_ONCE("a texture over a buffer was asked for that this driver cannot copy "
			"(a 2D one, inside the buffer, with its rows given, is what it can)\n");
		return nil;
	}
	id texture = [_owner newTextureWithDescriptor:descriptor];
	if (![texture isKindOfClass:[DtvMetalTexture class]]) {
		[texture release];
		return nil;
	}
	RW_ONCE("a texture over a buffer is a copy of the buffer's bytes, taken again when "
		"they change, and written back when the GPU draws into it\n");
	rw_back_wait_for_others((uint64_t)(uintptr_t)self, texture);
	[(DtvMetalTexture *)texture copyFromBuffer:self offset:offset bytesPerRow:bytesPerRow];
	return texture;
}

- (id)newLinearTextureWithDescriptor:(id)descriptor offset:(NSUInteger)offset
			 bytesPerRow:(NSUInteger)bytesPerRow
		       bytesPerImage:(NSUInteger)bytesPerImage
{
	(void)bytesPerImage;
	return [self newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
}
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers { }

@end

/*
 * dtvmetal_fence: THE WRITE-BACKS TO COME. A command buffer that drew into a copy of a surface has it written back
 * once the GPU has ended, on the waiter's thread (rw_waiter_queue), while the next ones are encoded. Until then the
 * surface is older than the copy, and whoever needs the surface itself waits (-dtvWaitForWriteBacks). One entry for
 * each written texture of each command buffer: what it is a copy of, and the texture. What a texture is over is an
 * IOSurface's number and the plane, or a buffer's address (rw_back_key). The planes of a surface share no pixel: with
 * the number alone, a draw into luma and chroma at once, which is how WindowServer draws a recording, was one into
 * two textures over the same pixels, and the GPU was waited for between any two such draws.
 */
static uint64_t
rw_back_key(IOSurfaceRef surface, NSUInteger plane)
{
	return (uint64_t)plane << 32 | IOSurfaceGetID(surface);
}

struct rw_back {
	uint64_t key;
	const void *by;      /* the texture object that was drawn into */
	bool imported;       /* the GPU draws into the surface itself: only its end is waited for */
};
static struct rw_back *rw_backs;
static unsigned rw_back_count, rw_back_room;
static pthread_mutex_t rw_back_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rw_back_gone = PTHREAD_COND_INITIALIZER;

static bool
rw_back_add(struct rw_back back)
{
	bool added = true;

	pthread_mutex_lock(&rw_back_lock);
	if (rw_back_count == rw_back_room) {
		unsigned room = rw_back_room != 0 ? rw_back_room * 2 : 16;
		struct rw_back *more = realloc(rw_backs, room * sizeof(*more));

		if (more != NULL) {
			rw_backs = more;
			rw_back_room = room;
		} else {
			added = false;
		}
	}
	if (added) {
		rw_backs[rw_back_count++] = back;
	}
	pthread_mutex_unlock(&rw_back_lock);
	return added;
}

static void
rw_back_done(struct rw_back back)
{
	pthread_mutex_lock(&rw_back_lock);
	for (unsigned i = 0; i < rw_back_count; i++) {
		if (rw_backs[i].key == back.key && rw_backs[i].by == back.by) {
			rw_backs[i] = rw_backs[--rw_back_count];
			break;
		}
	}
	pthread_cond_broadcast(&rw_back_gone);
	pthread_mutex_unlock(&rw_back_lock);
}

/* Whether the copy `by` is newer than the surface: its own write-back is to come. */
static bool
rw_back_of(const void *by)
{
	bool found = false;

	pthread_mutex_lock(&rw_back_lock);
	for (unsigned i = 0; i < rw_back_count && !found; i++) {
		found = rw_backs[i].by == by;
	}
	pthread_mutex_unlock(&rw_back_lock);
	return found;
}

/*
 * Until the texture use.by may be used: any write-back to come of another object is waited for, since what it is over
 * is read again (or written) by the processor; for one that is written again, so is its own, which reads the image
 * the GPU would be drawing over. Between two textures over imported surfaces the GPU's own order is enough.
 */
static void
rw_back_wait(struct rw_back use, bool written)
{
	pthread_mutex_lock(&rw_back_lock);
	for (unsigned i = 0; i < rw_back_count;) {
		const struct rw_back *b = &rw_backs[i];

		if (b->key == use.key && (b->by != use.by || written) && !(b->imported && use.imported)) {
			pthread_cond_wait(&rw_back_gone, &rw_back_lock);
			i = 0;
		} else {
			i++;
		}
	}
	pthread_mutex_unlock(&rw_back_lock);
}

static void
rw_back_wait_for_others(uint64_t key, const void *by)
{
	if (!rw_on_submission_thread) {
		rw_back_wait((struct rw_back){ .key = key, .by = by }, false);
	}
}

/*
 * The context's lock, to read what `key` names, by a program's thread that has waited for the write-backs: a run that
 * held the lock may have ordered another since, which the GPU makes while no lock is held. It is looked for again
 * with the lock, under which alone they are ordered, and waited for without it, since the waiter may need it.
 */
static void
rw_back_enter(uint64_t key, const void *by)
{
	for (;;) {
		bool comes = false;

		rw_pipe_enter();
		if (rw_on_submission_thread || rw_gpuout_mode() == 0) {
			return;
		}
		pthread_mutex_lock(&rw_back_lock);
		for (unsigned i = 0; i < rw_back_count; i++) {
			comes = comes || (rw_backs[i].key == key && rw_backs[i].by != by);
		}
		pthread_mutex_unlock(&rw_back_lock);
		if (!comes) {
			return;
		}
		rw_pipe_leave();
		rw_back_wait_for_others(key, by);
	}
}

/*
 * dtvmetal_gpuout=1: THE GPU WRITES THE SURFACES BACK. A texture that is a copy of a surface is copied into it, once
 * drawn, by a GPU job of its own that comes right after the drawing, where the processor took 20 ms for a frame of the
 * screen. The kernel maps the surface's memory for the GPU (dtvgpu_import=1; one handle a surface, for all the textures
 * over it) and makes the processor's caches forget it when the job ends. What the GPU cannot write, or once failed to,
 * the processor writes as before, with one line for each reason.
 *
 * Before the job the kernel cleans the caches only when it knows that the processor has written the surface since, and
 * it learns that from the seed, at an import. So the seed each surface had after our own last copy is kept here: when
 * it is another, somebody else has written, and the kernel is told (-dtvOrderCopyOut).
 */
static struct rw_out {
	uint32_t surface, seed;
	bool ours;   /* the GPU wrote it last, and left it with this seed */
	bool off;    /* a copy into it failed */
} rw_outs[64];
static unsigned rw_out_next;

/* The surface's entry, or a new one in the place of the oldest. rw_back_lock held. */
static struct rw_out *
rw_out_of(uint32_t surface)
{
	for (unsigned i = 0; i < 64; i++) {
		if (rw_outs[i].surface == surface) {
			return &rw_outs[i];
		}
	}
	struct rw_out *out = &rw_outs[rw_out_next++ % 64];

	*out = (struct rw_out){ .surface = surface };
	return out;
}

/* One line for each reason (a string constant) the processor is left a surface for. */
static void
rw_out_say(const char *reason, IOSurfaceRef surface, const char *detail)
{
	static const char *said[16];
	unsigned i = 0;

	pthread_mutex_lock(&rw_back_lock);
	while (i < 16 && said[i] != NULL && said[i] != reason) {
		i++;
	}
	BOOL first = i < 16 && said[i] == NULL;
	if (first) {
		said[i] = reason;
	}
	pthread_mutex_unlock(&rw_back_lock);
	if (first) {
		rw_print("dtvmetal_gpuout: surface %u (%zux%zu, %zu bytes a row) is written by the processor: %s%s\n",
		         IOSurfaceGetID(surface), IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface),
		         IOSurfaceGetBytesPerRow(surface), reason, detail);
	}
}

/* The seed moves, as after a lock to write, and nothing else happens. The kernel is told that this move was no
 * writer's (dtvfbdamage), when no other lock came between the two looks at the seed. */
static BOOL
rw_out_move_seed(IOSurfaceRef surface, struct rwa_device *device)
{
	const uint32_t before = IOSurfaceGetSeed(surface);

	for (IOSurfaceLockOptions how = kIOSurfaceLockAvoidSync;; how = 0) {
		if (IOSurfaceLock(surface, how, NULL) == kIOReturnSuccess) {
			IOSurfaceUnlock(surface, how, NULL);
			const uint32_t after = IOSurfaceGetSeed(surface);
			if (mesa.surface_seed != NULL && device != NULL && after == before + 1) {
				mesa.surface_seed(device, IOSurfaceGetID(surface), after);
			}
			return YES;
		}
		if (how == 0) {
			return NO;
		}
	}
}

/* the slices one element of a MTLTextureType is: a cube has six faces */
static unsigned
rw_type_faces(unsigned type)
{
	return type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray ? 6 : 1;
}

@implementation DtvMetalTexture

+ (void)load
{
	/* MTLTexture is what an application sees. MTLTextureImplementation is what Metal
	 * itself checks: -[MTLRenderPassColorAttachmentDescriptorInternal setTexture:]
	 * (0x181a350a0) asks conformsToProtocol: for it and reports "texture is not a
	 * MTLTextureImplementation." Only the conformance is tested on that path -- nothing
	 * sends its 68 members -- so declaring it is honest and is what lets a texture of ours
	 * be a render target at all. */
	const char *names[] = { "MTLTexture", "MTLTextureImplementation" };

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		Protocol *p = objc_getProtocol(names[i]);

		if (p == NULL) {
			continue;
		}
		if (!class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
			rw_print("class_addProtocol(%s) refused\n", names[i]);
		}
	}
}

- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device
			      texture:(struct rwa_texture *)texture
				shape:(const struct rwa_texture_shape *)shape
{
	self = [super init];
	if (self == nil) {
		MESA_VOID(texture_destroy, texture);
		return nil;
	}
	_owner = device;
	_texture = texture;
	_shape = *shape;
	_swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
						 MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
	return self;
}

/* Made from a heap: the heap is retained (it never retains its resources, so there is no
 * cycle), and its -dealloc gives the accounted space back. */
- (void)dtvSetHeap:(DtvMetalHeap *)heap offset:(NSUInteger)offset size:(NSUInteger)size
{
	_heap = [heap retain];
	_heapOffset = offset;
	_heapSize = size;
}

- (void)dealloc
{
	if (_heap != nil) {
		/* the space comes back when the resource is released, as MTLHeap's contract says,
		 * if -makeAliasable has not given it back before */
		[self makeAliasable];
		[_heap release];
	}
	if (_texture != NULL) {
		rw_destroy(RW_A_TEXTURE, _texture);
	}
	[self dtvDropReading];
	if (_out != NULL) {
		rw_destroy(RW_A_TEXTURE, _out);
	}
	[_copiedFromBuffer release];
	if (_copiedFrom != NULL) {
		CFRelease(_copiedFrom);
	}
	if (_importedSurface != NULL) {
		CFRelease(_importedSurface);
	}
	[_viewRoot release];
	[_viewOf release];
	[super dealloc];
}

/*
 * A view draws into the memory of the texture it views. When that texture is a copy of a surface
 * (or of a buffer), the copy is what must be written back after the draw, and the view holds no
 * surface of its own: ANGLE draws WebGL into a view of the texture it made from its IOSurface, and
 * without this the surface stayed as it was taken in, empty, while readPixels read the right
 * pixels from the GPU (m27-hw-90: 256x256 surfaces taken in, none written back).
 */
- (DtvMetalTexture *)dtvWriteBackTexture
{
	if (_copiedFrom == NULL && _copiedFromBuffer == nil && _viewRoot != nil &&
	    (_viewRoot->_copiedFrom != NULL || _viewRoot->_copiedFromBuffer != nil)) {
		RW_ONCE("a view of a copied surface was drawn into: written back through the texture it views\n");
		return _viewRoot;
	}
	return self;
}

/*
 * A copied surface is looked at again when it is used (a sampled hash of its pixels) and copied again when it
 * changed: a surface copied once was copied before its owner had drawn it (black).
 */
static uint64_t
rw_surface_hash(const uint8_t *base, size_t row, size_t rows, size_t bytes)
{
	uint64_t h = 1469598103934665603ull;
	/* dtvmetal_stats: the hash counts itself here, in the one function every call goes
	 * through. A copy's own clock never covers it -- in -copyFromSurface: the copy's
	 * clock starts after the hash returns, in -writeBackToSurface it stops before the
	 * hash is called -- so the hash's time is never inside a copy's time. Off, this
	 * is one test of a static. */
	uint64_t t_hash = rw_stats_period() != 0 ? mach_absolute_time() : 0;

	for (size_t y = 0; y < rows; y += 3) {
		const uint64_t *w = (const uint64_t *)(base + y * row);

		for (size_t x = 0; x < bytes / 8; x += 5) {
			h = (h ^ w[x]) * 1099511628211ull;
		}
	}
	if (t_hash != 0) {
		rw_stats_hash(&rw_counters, rw_stats_ns_since(t_hash));
	}
	return h;
}

/* The bytes of a row of `width` pixels of the surface: what the hash above must cover. Four bytes a pixel was right for
 * BGRA and left the right half of an 8-byte surface ('RGhA', the RGBA16Float of the icons) unhashed -- a change there
 * that the seed did not announce was never copied in (reports/night-c). */
static size_t
rw_surface_row_bytes(size_t element, size_t width, size_t row)
{
	if (element == 0 || element > 16) {
		element = 4;
	}
	return MIN(row, width * element);
}

/*
 * Extended-range colour in an RGBA16Float image (MTLPixelFormatRGBA16Float, 115) taken from a caller's memory. The
 * icons IconServices renders on 27.x are half floats in extended sRGB, and a vivid P3 colour has a NEGATIVE component
 * there: the Finder's blue is (-0.29, 0.72, 1.03) in the icon store's own copy of it (m27-mu-49,
 * /Library/Caches/com.apple.iconservices.store/3213E54A-....isdata.tmp: 6096 of its 10168 opaque pixels have one).
 * Through this device such a pixel comes out BLACK as a whole rather than clipped to the gamut -- the Dock's Finder
 * lost exactly its blue half, its white face and its light rim kept (reports/night-c): the window server's colour
 * conversion (the pipelines ...N3Oc3mtc4nlnlnl) takes the component through a power, a negative there is a NaN, and
 * the 3x3 matrix after it spreads the NaN to the three channels, which the 8-bit target stores as 0.
 *
 * This device answers NO to the extended-range families (supportsFamily 1002-1009) and drives an 8-bit sRGB display,
 * so a negative component has nowhere to be shown. dtvmetal_xrclamp=1 takes such an image in with every negative
 * component and every NaN as +0 -- the gamut clip the display's own unorm write would make -- and everything else,
 * values above 1 included, exactly as the caller wrote it. Opt-in because it changes data: a glass material's
 * signed-valued RGBA16Float texture, if one is uploaded, would lose its sign. Only images, at least 2x2: a one-row
 * texture is a lookup table (the compositor's own 256x1 transfer curve, "client storage texture 256x1 bpr 2048"),
 * whose negative entries are meant. Without the boot argument the first images are still counted and said.
 */
static bool
rw_xr_clamp_enabled(void)
{
	static int enabled = -1;

	if (enabled < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		enabled = dtv_boot_args(args, &size) == 0 &&
		    (at = strstr(args, "dtvmetal_xrclamp=")) != NULL && (at == args || at[-1] == ' ') &&
		    at[strlen("dtvmetal_xrclamp=")] == '1';
		if (enabled) {
			rw_print("dtvmetal_xrclamp=1: an RGBA16Float image taken from a caller's memory has its negative "
			         "and NaN components taken in as 0\n");
		}
	}
	return enabled;
}

/* The negative and the NaN half floats of `rows` rows of `halves` each; with `out`, the rows written there packed,
 * those components as +0. -0 is not counted: it is a zero. */
static size_t
rw_half_xr_scan(const uint8_t *bytes, size_t stride, size_t halves, size_t rows, uint16_t *out, size_t *nans)
{
	size_t negative = 0, nan = 0;

	for (size_t y = 0; y < rows; y++) {
		const uint8_t *in = bytes + y * stride;
		uint16_t *to = out != NULL ? out + y * halves : NULL;

		for (size_t x = 0; x < halves; x++) {
			uint16_t h;

			memcpy(&h, in + 2 * x, sizeof(h));
			bool is_nan = (h & 0x7c00u) == 0x7c00u && (h & 0x03ffu) != 0;
			bool is_negative = !is_nan && (h & 0x8000u) != 0 && (h & 0x7fffu) != 0;

			nan += is_nan;
			negative += is_negative;
			if (to != NULL) {
				to[x] = (is_nan || is_negative) ? 0 : h;
			}
		}
	}
	*nans = nan;
	return negative;
}

/* What -replaceRegion: hands the compiler library instead of the caller's RGBA16Float image: NULL to take the
 * caller's bytes as they are, else a packed copy (rows of width * 8 bytes) to free, its negative and NaN
 * components 0. The first twelve images of a process with either are said, clamped or not. */
static uint16_t *
rw_take_xr_image(const uint8_t *bytes, size_t stride, unsigned width, unsigned height)
{
	static unsigned said, looked;
	bool clamp = rw_xr_clamp_enabled();
	size_t nans = 0, negative;
	uint16_t *packed = NULL;

	/* without the clamp this is a diagnostic: the first 4096 images looked at, the first twelve said */
	if (!clamp && (said >= 12 || looked++ >= 4096)) {
		return NULL;
	}
	negative = rw_half_xr_scan(bytes, stride, (size_t)width * 4, height, NULL, &nans);
	if (negative == 0 && nans == 0) {
		return NULL;
	}
	if (clamp) {
		packed = malloc((size_t)width * 8 * height);
		if (packed != NULL) {
			rw_half_xr_scan(bytes, stride, (size_t)width * 4, height, packed, &nans);
		}
	}
	if (said < 12) {
		said++;
		rw_print("an RGBA16Float image %ux%u from the caller's memory holds %zu negative and %zu NaN components of "
		         "%zu (extended range): %s\n", width, height, negative, nans, (size_t)width * 4 * height,
		         packed != NULL ? "taken in as 0 (dtvmetal_xrclamp=1)"
		         : clamp ? "taken as they are, no memory for the clamped copy"
		         : "taken as they are; a pixel with one is drawn black (dtvmetal_xrclamp=1 takes them as 0)");
	}
	return packed;
}

- (void)copyFromSurface:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
	/* the context's lock before the surface's, here and in -writeBackToSurface; and the seed before the pixels: a
	 * writer that begins meanwhile (its lock moves the seed, and keeps nobody of this process out) has them read again */
	rw_back_enter(rw_back_key(surface, plane), self);
	uint32_t seed = IOSurfaceGetSeed(surface);
	BOOL locked = IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess;
	struct rw_plane from;

	if (rw_surface_plane(surface, plane, &from)) {
		size_t row_bytes = rw_surface_row_bytes(from.element, _shape.width, from.row);
		uint64_t h = rw_surface_hash(from.base, from.row, _shape.height, row_bytes);

		/* The first look after the GPU's copy out, when no writer has said a word since: the surface is this
		 * texture's image, and the look only learns its sum, for the next ones. Taking it in cost 15 to 20 ms a
		 * frame wherever one surface waits more than 100 ms for its next frame (m27-hw-206), and made
		 * the next copy out one of the whole texture. */
		if (_copiedFrom != NULL && (h == _copiedHash || (_copiedByGPU && seed == _copiedSeed))) {
			_copiedStable++;
			_copiedHash = h;
		} else {
			/* dtvmetal_stats: only a copy that really happened counts. The clock
			 * starts after rw_surface_hash returned, so the hash's own time --
			 * which counts itself there -- is not inside this copy's time. */
			uint64_t t_copy = rw_stats_period() != 0 ? mach_absolute_time() : 0;
			[self dtvWriteRegion:MTLRegionMake2D(0, 0, _shape.width, _shape.height) mipmapLevel:0 slice:0
				   withBytes:from.base bytesPerRow:from.row];
			if (t_copy != 0) {
				rw_stats_copy_in(&rw_counters, (uint64_t)row_bytes * _shape.height,
						 rw_stats_ns_since(t_copy));
			}
			if (IOSurfaceGetPlaneCount(surface) == 0) {
				rw_say_surface_colour(surface, from.base, from.row, _shape.width, _shape.height,
						      true);
			}
			_copiedStable = 0;
			_copiedHash = h;
		}
	}
	if (locked) {
		IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
	}
	if (_copiedFrom == NULL) {
		_copiedFrom = (IOSurfaceRef)CFRetain(surface);
		_plane = plane;
	}
	_copiedAt = mach_absolute_time();
	_copiedSeed = seed;
	_copiedByGPU = NO;
	rw_pipe_leave();
}

/*
 * And the other way: what the GPU drew into the copy, written to the surface it is a copy of. Without
 * it a pass that renders into a surface the GPU could not take drew into this driver's copy alone --
 * under QEMU, with no HakiosGPU to give a surface's memory to, that is every surface, the display's
 * own included, and not one frame CoreAnimation drew through Metal reached the screen. Called by the
 * command buffer once its work has finished, for each copy it drew or blitted into. The surface's
 * new seed and contents are taken as the copy's, so the copy is not taken back in again.
 */
- (IOSurfaceRef)dtvWrittenSurface
{
	if (_copiedFromBuffer != nil) {
		return NULL;
	}
	/* an imported surface is written too, by the GPU itself: its pool must not hand it out meanwhile */
	return _copiedFrom != NULL ? _copiedFrom : _importedSurface;
}

/* What this texture is a copy of, or is over, for the table above; NO for a texture of its own. */
- (BOOL)dtvBack:(struct rw_back *)back
{
	*back = (struct rw_back){ .by = self };
	if (_copiedFromBuffer != nil) {
		back->key = (uint64_t)(uintptr_t)_copiedFromBuffer;
		return YES;
	}
	if (_copiedFrom != NULL || _importedSurface != NULL) {
		back->key = rw_back_key(_copiedFrom != NULL ? _copiedFrom : _importedSurface, _plane);
		back->imported = _copiedFrom == NULL;
		return YES;
	}
	return NO;
}

/* The context's lock, to take in what this texture is a copy of. */
- (void)dtvEnterToRead
{
	struct rw_back use;

	if ([[self dtvWriteBackTexture] dtvBack:&use]) {
		rw_back_enter(use.key, use.by);
	} else {
		rw_pipe_enter();
	}
}

- (void)dtvWaitForWriteBack:(BOOL)written
{
	struct rw_back use;

	if (!rw_on_submission_thread && [[self dtvWriteBackTexture] dtvBack:&use]) {
		rw_back_wait(use, written);
	}
}

/* The image as the command buffer that is being run leaves it, to be read when the GPU has drawn it. */
- (void)dtvTakeReading
{
	[self dtvDropReading];
	if (_copiedFrom != NULL && !_outOrdered && mesa.reading_create != NULL) {
		_reading = MESA(reading_create, _texture);
	}
}

- (void)dtvDropReading
{
	if (_reading != NULL) {
		mesa.reading_destroy(_reading);
		_reading = NULL;
	}
}

- (struct rwa_texture *)dtvImportCopied:(char *)why size:(size_t)size
{
	struct rwa_texture_shape shape = _shape;

	shape.usage = MTLTextureUsageRenderTarget;
	return rwd_texture_for_surface([(DtvMetalDevice *)_owner mesaDevice], _copiedFrom, 0, &shape, NULL, why, size);
}

/* Why the GPU never writes this texture's surface, or NULL. */
- (const char *)dtvNoCopyOut
{
	if (_plane != 0 || IOSurfaceGetPlaneCount(_copiedFrom) != 0) {
		return "it has planes";
	}
	if (_shape.type != MTLTextureType2D || _shape.sample_count > 1 || _shape.mip_levels > 1 ||
	    _shape.array_length > 1 || _shape.depth > 1) {
		return "the texture is not one plain image";
	}
	if (IOSurfaceGetWidth(_copiedFrom) != _shape.width || IOSurfaceGetHeight(_copiedFrom) != _shape.height) {
		return "the texture has another size";
	}
	if (IOSurfaceGetBytesPerRow(_copiedFrom) % 64 != 0) {
		return "its rows are not a multiple of 64 bytes";
	}
	if ((uintptr_t)IOSurfaceGetBaseAddress(_copiedFrom) % 4096 != 0) {
		return "it does not start on a page";
	}
	return NULL;
}

/* With the context's lock, once the work that draws this texture is recorded. */
- (BOOL)dtvOrderCopyOut
{
	char detail[512] = { 0 };
	IOSurfacePurgeabilityState kept = kIOSurfacePurgeableNonVolatile;

	if (_outOff || _copiedFrom == NULL || rw_gpuout_mode() == 0) {
		return NO;
	}
	const char *reason = [self dtvNoCopyOut];
	uint32_t surface = IOSurfaceGetID(_copiedFrom), seed = IOSurfaceGetSeed(_copiedFrom);

	pthread_mutex_lock(&rw_back_lock);
	struct rw_out *known = rw_out_of(surface);
	BOOL ours = known->ours && known->seed == seed;
	_outOff = reason != NULL || known->off;
	pthread_mutex_unlock(&rw_back_lock);
	if (_outOff) {
		if (reason != NULL) {
			rw_out_say(reason, _copiedFrom, "");
		}
		return NO;
	}
	(void)IOSurfaceSetPurgeable(_copiedFrom, kIOSurfacePurgeableKeepCurrent, &kept);
	if (kept != kIOSurfacePurgeableNonVolatile) {
		rw_out_say("its memory may be taken away", _copiedFrom, "");
		return NO;
	}
	if (_out == NULL || !ours) {
		struct rwa_texture *to = [self dtvImportCopied:detail size:sizeof(detail)];

		/* The first import forgets that a job of ours ran, and the second then takes a seed that moved for a
		 * write of the processor's: the kernel cleans its caches before the job, and no line of it that is
		 * still dirty lands on what the GPU writes. */
		if (to != NULL && !ours) {
			struct rwa_texture *again = NULL;

			if (rw_out_move_seed(_copiedFrom, [(DtvMetalDevice *)_owner mesaDevice])) {
				seed = IOSurfaceGetSeed(_copiedFrom);
				again = [self dtvImportCopied:detail size:sizeof(detail)];
			}
			rw_destroy(RW_A_TEXTURE, to);
			to = again;
		}
		if (_out != NULL) {
			rw_destroy(RW_A_TEXTURE, _out);
		}
		_out = to;
	}
	/* The surface is this texture's image as its last copy left it: only what was drawn since is copied. */
	BOOL changed = ours && _copiedSeed == seed && mesa.texture_copy_out_changed != NULL;
	if (_out == NULL ||
	    (changed ? MESA(texture_copy_out_changed, _texture, _out, detail, sizeof(detail))
	             : MESA(texture_copy_out, _texture, _out, detail, sizeof(detail))) != 0) {
		_outOff = YES;
		rw_out_say("the GPU does not take it: ", _copiedFrom, detail);
		[self dtvForgetCopyOut];
		return NO;
	}
	_outSeed = seed;   /* (what the kernel was told: a writer from here on is seen by -dtvCopyOutDone) */
	_outOrdered = YES;
	return YES;
}

/* The copy did not end well, and the drawing did: the processor writes this frame and the next ones. */
- (void)dtvCopyOutFailed:(const char *)why
{
	if (_outOrdered) {
		_outOrdered = NO;
		_outOff = YES;
		pthread_mutex_lock(&rw_back_lock);
		*rw_out_of(IOSurfaceGetID(_copiedFrom)) = (struct rw_out){ .surface = IOSurfaceGetID(_copiedFrom), .off = true };
		pthread_mutex_unlock(&rw_back_lock);
		rw_out_say("the GPU's copy failed: ", _copiedFrom, why);
		[self dtvForgetCopyOut];
	}
}

/* What the surface holds is not known to be the GPU's: the next copy into it begins as the first did. */
- (void)dtvCopyOutLost
{
	pthread_mutex_lock(&rw_back_lock);
	rw_out_of(IOSurfaceGetID(_copiedFrom))->ours = false;
	pthread_mutex_unlock(&rw_back_lock);
}

/* No copy is on its way (it failed, and so did the drawing), or none will be: the surface's memory given back. */
- (void)dtvForgetCopyOut
{
	if (_outOrdered) {
		_outOrdered = NO;
		[self dtvCopyOutLost];
	}
	if (_outOff && _out != NULL) {
		rw_destroy(RW_A_TEXTURE, _out);
		_out = NULL;
	}
}

/*
 * The GPU's copy has ended: the surface's seed moves, and the surface is this texture's image. NO when there is none,
 * or when somebody else has locked the surface to write since it was ordered: the kernel did not know, so what they
 * wrote may lie over the GPU's pixels, and the processor has to write this frame. The next copy tells the kernel.
 */
- (BOOL)dtvCopyOutDone
{
	if (!_outOrdered) {
		return NO;
	}
	uint64_t t_copy = rw_stats_period() != 0 ? mach_absolute_time() : 0;
	uint32_t surface = IOSurfaceGetID(_copiedFrom);

	_outOrdered = NO;
	if (IOSurfaceGetSeed(_copiedFrom) != _outSeed) {
		[self dtvCopyOutLost];
		rw_out_say("somebody else wrote it meanwhile (this frame only)", _copiedFrom, "");
		return NO;
	}
	BOOL ours = rw_out_move_seed(_copiedFrom, [(DtvMetalDevice *)_owner mesaDevice]);
	_copiedSeed = IOSurfaceGetSeed(_copiedFrom);
	_copiedAt = mach_absolute_time();
	_copiedHash = 0;   /* not known, and to be read only if the surface has to be looked at */
	_copiedByGPU = ours;
	pthread_mutex_lock(&rw_back_lock);
	struct rw_out *out = rw_out_of(surface);
	out->ours = ours;
	out->seed = _copiedSeed;
	pthread_mutex_unlock(&rw_back_lock);
	if (t_copy != 0) {
		rw_stats_copy_out(&rw_counters, (uint64_t)IOSurfaceGetBytesPerRow(_copiedFrom) * _shape.height,
				 rw_stats_ns_since(t_copy));
	}
	return YES;
}

static BOOL rw_display_shows(uint32_t surface);

- (BOOL)dtvMayLeaveEarly
{
	if (!_outOrdered || _copiedFrom == NULL) {
		return NO;
	}
	if (!_shown && (++_asked & (_asked - 1)) == 0) {
		_shown = rw_display_shows(IOSurfaceGetID(_copiedFrom));
	}
	return _shown;
}

/* The seed moves now, and again when the frame is there: the display takes a surface with the seed it knows for the
 * picture it has (dtvPresent). */
- (void)dtvLeavesEarly
{
	if (IOSurfaceGetSeed(_copiedFrom) == _outSeed &&
	    rw_out_move_seed(_copiedFrom, [(DtvMetalDevice *)_owner mesaDevice])) {
		_outSeed = IOSurfaceGetSeed(_copiedFrom);
	}
}

/* The imported IOSurface this texture draws into (dtvgpu_import=1), retained. */
- (void)dtvSetDrawable:(BOOL)drawable
{
	_drawable = drawable;
}

- (void)dtvSetImportedSurface:(IOSurfaceRef)surface
{
	if (_importedSurface != NULL) {
		CFRelease(_importedSurface);
	}
	_importedSurface = surface != NULL ? (IOSurfaceRef)CFRetain(surface) : NULL;
	_importEnd.pixels_done = false;
	_importEnd.seed_moved = false;
}

- (void)dtvSetSwizzle:(MTLTextureSwizzleChannels)swizzle { _swizzle = swizzle; }

- (IOSurfaceRef)dtvImportedSurface
{
	return _importedSurface;
}

/*
 * The end of a run that drew into an imported surface: the pixels are complete
 * (the run has finished, the GPU has left the surface), and only NOW the seed
 * moves -- import.h's order, the same order today's -writeBackToSurface keeps
 * (the pixels out, then the seed at its unlock). The lock option avoids a
 * synchronisation: the pair moves the seed and nothing else. dtvPresent() skips
 * a frame whose seeds and sampled pixels are unchanged, so without this move a
 * small change would be ignored. YES when this texture is an imported surface
 * and its seed moved.
 */
- (BOOL)dtvFinishImportedSurface
{
	if (_importedSurface == NULL) {
		return NO;
	}
	rw_import_end_pixels(&_importEnd);
	if (!rw_import_end_may_move_seed(&_importEnd)) {
		return NO;
	}
	if (!rw_out_move_seed(_importedSurface, [(DtvMetalDevice *)_owner mesaDevice])) {
		return NO;
	}
	rw_import_end_seed_moved(&_importEnd);
	return YES;
}

/* dtvmetal_dtrace: which surface this texture is a copy of, when that copy was taken and with
 * which of the surface's seeds, and the number the texture prints as. The number is given on the
 * first trace that names the texture and kept after: a file's lines then name the same texture
 * with the same number, and two boots' files name them with numbers that can be put side by
 * side. */
- (IOSurfaceRef)dtvCopiedSurface
{
	return _copiedFrom;
}

- (id)dtvCopiedBuffer
{
	return _copiedFromBuffer;
}

- (uint64_t)dtvCopiedAt
{
	return _copiedAt;
}

- (uint32_t)dtvCopiedSeed
{
	return _copiedSeed;
}

- (unsigned)dtvTraceId
{
	if (_traceId == 0) {
		_traceId = rw_dtrace_texture_number();
	}
	return _traceId;
}

- (void)writeBackToSurface
{
	if (_copiedFromBuffer != nil) {
		uint8_t *base = [_copiedFromBuffer dtvContents];
		size_t rows = _shape.height ? _shape.height : 1;

		if (base != NULL) {
			[_copiedFromBuffer dtvWaitForGPU:YES];
			/* dtvmetal_stats: the copy's clock stops when getBytes returns, before
			 * the hash below, so the hash's time is not inside the copy's. */
			uint64_t t_copy = rw_stats_period() != 0 ? mach_absolute_time() : 0;
			[self getBytes:base + _bufferOffset bytesPerRow:_bufferRow
			    fromRegion:MTLRegionMake2D(0, 0, _shape.width, rows) mipmapLevel:0];
			if (t_copy != 0) {
				rw_stats_copy_out(&rw_counters, (uint64_t)_bufferRow * rows,
						 rw_stats_ns_since(t_copy));
			}
			/* the other textures over this buffer have to look; this one holds what was written */
			(void)[(DtvMetalBuffer *)_copiedFromBuffer mesaBuffer];
			rw_follow_looked(&_follow, [(DtvMetalBuffer *)_copiedFromBuffer dtvChanges], rw_this_run);
			_copiedHash = 0;
		}
		return;
	}
	if (_copiedFrom == NULL) {
		return;
	}
	if ([self dtvCopyOutDone]) {
		return;
	}
	BOOL reads = _reading == NULL;   /* (-getBytes: below) */
	if (reads) {
		rw_pipe_enter();
	}
	BOOL locked = IOSurfaceLock(_copiedFrom, 0, NULL) == kIOReturnSuccess;
	struct rw_plane to;
	bool there = rw_surface_plane(_copiedFrom, _plane, &to);
	size_t width = there ? MIN((size_t)_shape.width, to.width) : 0;
	size_t height = there ? MIN((size_t)_shape.height, to.height) : 0;

	if (width != 0 && height != 0) {
		/* dtvmetal_stats: as above, the clock stops at getBytes; the rw_surface_hash
		 * below (which counts itself) runs after it */
		uint64_t t_copy = rw_stats_period() != 0 ? mach_absolute_time() : 0;
		if (_reading != NULL) {
			mesa.reading_read(_reading, (unsigned)width, (unsigned)height, to.base, to.row);
		} else {
			[self getBytes:to.base bytesPerRow:to.row fromRegion:MTLRegionMake2D(0, 0, width, height)
			    mipmapLevel:0];
		}
		if (t_copy != 0) {
			rw_stats_copy_out(&rw_counters,
					 (uint64_t)rw_surface_row_bytes(to.element, width, to.row) * height,
					 rw_stats_ns_since(t_copy));
		}
		if (IOSurfaceGetPlaneCount(_copiedFrom) == 0) {
			rw_say_surface_colour(_copiedFrom, to.base, to.row, width, height, false);
		}
	}
	if (locked) {
		IOSurfaceUnlock(_copiedFrom, 0, NULL);
	}
	if (reads) {
		rw_pipe_leave();
	}
	if (there) {
		_copiedHash = rw_surface_hash(to.base, to.row, MIN((size_t)_shape.height, to.height),
					      rw_surface_row_bytes(to.element, _shape.width, to.row));
	}
	_copiedSeed = IOSurfaceGetSeed(_copiedFrom);
	_copiedByGPU = NO;
	_copiedAt = mach_absolute_time();
}

/*
 * What the first forty large surfaces of each kind were drawn as, written back, and what the first few taken in
 * held (`in`): the mean of each byte of a 4-byte pixel over a grid of them, and how many are not
 * black. A display that shows black after a frame is a window server that drew black, a driver
 * that wrote nothing, or layers that came in black, and these lines tell the three apart without
 * a screenshot of every layer.
 */
static void
rw_say_surface_colour(IOSurfaceRef surface, const uint8_t *base, size_t row, size_t width, size_t height,
		      bool in)
{
	static unsigned said[2];
	uint64_t sum[4] = { 0, 0, 0, 0 }, n = 0, lit = 0;

	if (said[in] >= 40 || width < 256 || height < 256 || IOSurfaceGetBytesPerElement(surface) != 4) {
		return;
	}
	said[in]++;
	for (size_t y = 0; y < height; y += height / 32) {
		for (size_t x = 0; x < width; x += width / 32) {
			const uint8_t *p = base + y * row + x * 4;

			for (unsigned k = 0; k < 4; k++) {
				sum[k] += p[k];
			}
			lit += (p[0] | p[1] | p[2]) != 0;
			n++;
		}
	}
	rw_print("surface %u (%zux%zu) %s: bytes on average %llu %llu %llu %llu, %llu of %llu "
	         "sampled pixels not black\n", IOSurfaceGetID(surface), width, height,
	         in ? "taken in" : "written back",
	         (unsigned long long)(sum[0] / n), (unsigned long long)(sum[1] / n),
	         (unsigned long long)(sum[2] / n), (unsigned long long)(sum[3] / n),
	         (unsigned long long)lit, (unsigned long long)n);
}

- (void)copyFromBuffer:(id)buffer offset:(NSUInteger)offset bytesPerRow:(NSUInteger)row
{
	/* The caller's pages first. A no-copy buffer -- the one under a client storage texture
	 * (newTiledTextureWithBytesNoCopy:) -- takes its caller's pages in again only when it is asked
	 * for as the GPU's (-mesaBuffer, once a command buffer), and nothing asked for this one: only the
	 * texture over it is ever bound. So the texture kept the pages as they were when it was made, and
	 * CoreAnimation fills them after it makes the texture -- the desktop icon of 64x64 went blank at
	 * the recompose of the Finder's desktop window in m27-mu-37/47/49 although the hash below is
	 * complete (reports/night-c). */
	[(DtvMetalBuffer *)buffer dtvLookAtCaller];
	const uint8_t *base = [(DtvMetalBuffer *)buffer dtvContents];

	if (base == NULL) {
		return;
	}
	/* This runs at every draw that binds the texture: the bytes are read only when they may have changed. */
	unsigned changes = [(DtvMetalBuffer *)buffer dtvChanges];

	if (!rw_follow_must_look(&_follow, changes, [(DtvMetalBuffer *)buffer dtvContentsGiven], rw_this_run)) {
		return;
	}
	rw_follow_looked(&_follow, changes, rw_this_run);
	if (_copiedFromBuffer == nil) {
		_copiedFromBuffer = [buffer retain];
		_bufferOffset = offset;
		_bufferRow = row;
	}
	[(DtvMetalBuffer *)buffer dtvWaitForGPU:NO];
	/* the full hash, not the sampled one: the buffer stage (mesaBuffer) refreshes _contents with
	 * a sum of every word, so a write caught there can still fall between the sampled words here
	 * and the texture would keep its first (possibly still empty) copy -- the desktop icon's
	 * layer going blank at the next recompose, m27-mu-47 T+35 -> T+40 */
	uint64_t t_hash = rw_stats_period() != 0 ? mach_absolute_time() : 0;
	uint64_t h = rw_bytes_hash_slow(base + offset, row * (_shape.height ? _shape.height : 1));

	if (t_hash != 0) {
		rw_stats_hash(&rw_counters, rw_stats_ns_since(t_hash));
	}
	if (_copiedAt != 0 && h == _copiedHash) {
		return;
	}
	[self dtvWriteRegion:MTLRegionMake2D(0, 0, _shape.width, _shape.height ? _shape.height : 1) mipmapLevel:0 slice:0
		   withBytes:base + offset bytesPerRow:row];
	if (_shape.mip_levels > 1 && mesa.generate_mipmaps != NULL) {
		/* the bytes are the first level's; Metal gives a texture over a buffer no other, but one was asked for */
		char why[256] = { 0 };

		if (MESA(generate_mipmaps, _texture, why, sizeof(why)) != 0) {
			rw_print("%s\n", why);
		}
	}
	_copiedHash = h;
	_copiedAt = mach_absolute_time();
}

/*
 * QuartzCore's word that the processor wrote the texture's storage (a client storage texture's memory, or the
 * surface it was made over). The forwarder answered it until m27-mu-50, where its setReturnValue: on a void method
 * ended the first WindowServer with SIGTRAP (reports/night-a section 4). This driver's texture is a copy of that
 * storage, so the answer is to forget the copy: the next use takes it again -- the buffer's look at its caller's
 * pages and the texture's own hash and seed are all reset, so neither can decide that nothing changed.
 */
- (void)didModifyData
{
	RW_ONCE("didModifyData: the texture's copy of its storage is taken again at its next use\n");
	if (_copiedFromBuffer != nil && [_copiedFromBuffer isKindOfClass:[DtvMetalBuffer class]]) {
		[(DtvMetalBuffer *)_copiedFromBuffer dtvCallerBytesModified];
	}
	if (_copiedFrom != NULL) {
		_copiedSeed = IOSurfaceGetSeed(_copiedFrom) - 1;
	}
	_copiedHash = 0;
	_copiedAt = 0;
	rw_follow_forget(&_follow);
}

/*
 * What the command buffer that is being run (on this thread) has drawn into so far, and not written back: its own
 * -dtvWritten list as it grows. The write-backs are made at the end of the run, once for all the draws; but another
 * texture over the same surface is a copy of its own, and what reads it later in the same buffer has to see what was
 * drawn. After Project Malum 07dc61b, MIT, whose copies had the same trouble.
 */
static __thread NSMutableArray *rw_run_written;

- (void)dtvTakeInOthers
{
	struct rw_back mine, theirs;
	NSMutableArray *found = nil;

	if ([rw_run_written count] == 0 || ![self dtvBack:&mine]) {
		return;
	}
	for (DtvMetalTexture *other in rw_run_written) {
		if ([other dtvRoot] != self && [other dtvBack:&theirs] && theirs.key == mine.key) {
			if (found == nil) {
				found = [NSMutableArray array];
			}
			[found addObject:other];
		}
	}
	if (found == nil) {
		return;
	}
	RW_ONCE("a command buffer drew into a surface through one texture and goes on with another: written back in "
		"between\n");
	char why[512] = { 0 };

	if (mesa.finish != NULL && MESA(finish, [_owner mesaDevice], why, sizeof(why)) != 0) {
		rw_print("the drawing into a surface that another texture is over did not finish: %s\n", why);
		return;
	}
	_sharedRun = rw_this_run;
	for (DtvMetalTexture *other in found) {
		other->_sharedRun = rw_this_run;
		[other writeBackToSurface];
		(void)[other dtvFinishImportedSurface];
		[rw_run_written removeObjectIdenticalTo:other];
	}
}

- (BOOL)dtvSharedInThisRun { return _sharedRun != 0 && _sharedRun == rw_this_run; }

- (struct rwa_texture *)mesaTexture
{
	if (_viewRoot != nil) {
		/* a view is over the memory of the texture it views, and that one takes in what it is a copy of */
		(void)[_viewRoot mesaTexture];
		return _texture;
	}
	if (rw_run_written != nil && (_copiedFrom != NULL || _copiedFromBuffer != nil || _importedSurface != NULL)) {
		[self dtvTakeInOthers];
	}
	if ((_copiedFromBuffer != nil || _copiedFrom != NULL) && rw_back_of(self)) {
		return _texture;   /* dtvmetal_fence: what this is a copy of is older */
	}
	if (_copiedFromBuffer != nil) {
		[self copyFromBuffer:_copiedFromBuffer offset:_bufferOffset bytesPerRow:_bufferRow];
	}
	if (_copiedFrom != NULL) {
		static mach_timebase_info_data_t tb;

		if (tb.denom == 0) {
			mach_timebase_info(&tb);
		}
		/* copied again at once when its writer has said so (the seed: who writes a surface locks it), and otherwise looked
		 * at every 100 ms, every 250 ms once it has not changed for two seconds (a second left text and masks stale long
		 * enough to be seen); copied only when it has changed */
		if (IOSurfaceGetSeed(_copiedFrom) != _copiedSeed ||
		    (mach_absolute_time() - _copiedAt) * tb.numer / tb.denom > (_copiedStable < 20 ? 100000000ull : 250000000ull)) {
			[self copyFromSurface:_copiedFrom plane:_plane];
		}
	}
	return _texture;
}

- (id)device                       { return _owner; }
- (NSUInteger)width                { return _shape.width; }
- (NSUInteger)height               { return _shape.height; }
- (NSUInteger)depth                { return _shape.depth; }
- (NSUInteger)mipmapLevelCount     { return _shape.mip_levels; }
- (NSUInteger)arrayLength          { return _shape.array_length; }
- (NSUInteger)sampleCount          { return _shape.sample_count; }
- (NSUInteger)pixelFormat          { return _shape.pixel_format; }
- (NSUInteger)textureType          { return _shape.type; }
/* A texture asked for with no usage (a layer that is not framebufferOnly asks so) may do anything, and a Mac says it
 * in full, for every format: read, write, render target, other formats.  Core Image reads the answer: into a texture
 * that says 0 it draws nothing. */
- (NSUInteger)usage                { return _shape.usage != 0 ? _shape.usage : 0x17; }
- (BOOL)isFramebufferOnly          { return NO; }
- (BOOL)allowGPUOptimizedContents  { return NO; }
/* What a view was asked of, a view itself where it was, and where in it this one starts: Metal's answers, like
 * the buffer's below, are an M4's (macOS 27.0.1). A texture with memory of its own has no parent. */
- (id)parentTexture                { return _viewOf; }
- (NSUInteger)parentRelativeLevel  { return _viewLevel; }
- (NSUInteger)parentRelativeSlice  { return _viewSlice; }
/* The buffer a texture was made on, which its views answer too. This driver's texture is a copy of the buffer's
 * bytes, taken again when they change and written back; the application's is over them. */
- (id)buffer                       { return [self dtvRoot]->_copiedFromBuffer; }
- (NSUInteger)bufferOffset         { return [self dtvRoot]->_bufferOffset; }
- (NSUInteger)bufferBytesPerRow    { return [self dtvRoot]->_bufferRow; }
- (DtvMetalTexture *)dtvRoot       { return _viewRoot != nil ? _viewRoot : self; }
- (id)iosurface                    { return nil; }
- (NSUInteger)iosurfacePlane       { return 0; }
/* MTLStorageModeShared, except for a multisample texture, which Metal does not allow to be
 * one: "MTLTextureDescriptor: Multisample textures cannot be allocated with
 * MTLStorageModeShared on this device" is Metal's own sentence, in the framework's own
 * __cstring and not in the validation layer. Answering Private for one is not bookkeeping
 * -- Shared is what makes -replaceRegion: and -getBytes: legal, and those are exactly the
 * two calls the compiler library refuses on a multisample texture (and refuses because
 * neither side can give the samples of a texel a defined order through a map). So the
 * storage mode this reports and the calls that work on it say the same thing. */
- (NSUInteger)storageMode
{
	return _shape.sample_count > 1 ? 2 : 0;   /* MTLStorageModePrivate : Shared */
}
- (NSUInteger)cpuCacheMode         { return 1; }
- (NSUInteger)resourceOptions      { return 0; }
- (NSUInteger)hazardTrackingMode   { return 0; }
- (NSUInteger)allocatedSize        { return 0; }   /* not accounted for yet, and says so */
/* MTLPurgeableStateNonVolatile, for the reason written over the buffer's own: a texture of
 * the compiler library's is held until it is destroyed, so there is no volatile state to
 * report and zero was not a state at all. */
- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2; }
- (id)heap                         { return _heap; }
- (NSUInteger)heapOffset           { return _heapOffset; }
- (BOOL)isAliasable                { return atomic_load(&_aliasable); }
/* as the buffer's, and for its reason */
- (void)makeAliasable
{
	if (_heap != nil && !atomic_exchange(&_aliasable, true)) {
		[_heap dtvGiveBack:_heapOffset size:_heapSize];
	}
}

- (void)replaceRegion:(MTLRegion)region
	  mipmapLevel:(NSUInteger)level
		slice:(NSUInteger)slice
	    withBytes:(const void *)bytes
	  bytesPerRow:(NSUInteger)stride
	bytesPerImage:(NSUInteger)image
{
	(void)image;
	[self dtvWaitForWriteBack:YES];   /* the image that goes to the surface is the one that was drawn */
	[self dtvWriteRegion:region mipmapLevel:level slice:slice withBytes:bytes bytesPerRow:stride];
}

/* The same for this driver's own copies, which are made with the context's lock and wait for nothing. */
- (void)dtvWriteRegion:(MTLRegion)region
	   mipmapLevel:(NSUInteger)level
		 slice:(NSUInteger)slice
	     withBytes:(const void *)bytes
	   bytesPerRow:(NSUInteger)stride
{
	char why[256] = { 0 };
	unsigned origin[3] = { (unsigned)region.origin.x, (unsigned)region.origin.y,
			       (unsigned)region.origin.z };
	unsigned size[3] = { (unsigned)region.size.width, (unsigned)region.size.height,
			     (unsigned)region.size.depth };
	uint16_t *xr = NULL;

	/* an RGBA16Float image's extended-range components (rw_take_xr_image above) */
	if (_shape.pixel_format == 115 && bytes != NULL && size[0] >= 2 && size[1] >= 2 && size[2] <= 1 &&
	    stride >= (NSUInteger)size[0] * 8) {
		xr = rw_take_xr_image(bytes, stride, size[0], size[1]);
		if (xr != NULL) {
			bytes = xr;
			stride = (NSUInteger)size[0] * 8;
		}
	}
	rw_pipe_enter();
	if (MESA(texture_write, _texture, (unsigned)level, (unsigned)slice, origin, size, bytes,
			       stride, why, sizeof(why)) != 0) {
		rw_print("writing texels: %s\n", why);
	}
	rw_pipe_leave();
	free(xr);
}

- (void)replaceRegion:(MTLRegion)region
	  mipmapLevel:(NSUInteger)level
	    withBytes:(const void *)bytes
	  bytesPerRow:(NSUInteger)stride
{
	[self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:stride
	      bytesPerImage:0];
}

- (void)getBytes:(void *)bytes
     bytesPerRow:(NSUInteger)stride
   bytesPerImage:(NSUInteger)image
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
	   slice:(NSUInteger)slice
{
	char why[256] = { 0 };
	unsigned origin[3] = { (unsigned)region.origin.x, (unsigned)region.origin.y,
			       (unsigned)region.origin.z };
	unsigned size[3] = { (unsigned)region.size.width, (unsigned)region.size.height,
			     (unsigned)region.size.depth };

	(void)image;
	rw_pipe_enter();
	if (MESA(texture_read, _texture, (unsigned)level, (unsigned)slice, origin, size, bytes,
			      stride, why, sizeof(why)) != 0) {
		rw_print("reading texels: %s\n", why);
	}
	rw_pipe_leave();
}

- (void)getBytes:(void *)bytes
     bytesPerRow:(NSUInteger)stride
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
{
	[self getBytes:bytes bytesPerRow:stride bytesPerImage:0 fromRegion:region
	   mipmapLevel:level slice:0];
}

- (BOOL)dtvReadDepth:(float *)depth
		 stencil:(uint8_t *)stencil
	      fromRegion:(MTLRegion)region
{
	char why[256] = { 0 };
	unsigned origin[3] = { (unsigned)region.origin.x, (unsigned)region.origin.y,
			       (unsigned)region.origin.z };
	unsigned size[3] = { (unsigned)region.size.width, (unsigned)region.size.height,
			     (unsigned)region.size.depth };

	if (mesa.depth_read == NULL) {
		rw_print("this compiler library has no rwa_depth_read, so it is "
		         "older than this driver and cannot say what a depth buffer holds\n");
		return NO;
	}
	rw_pipe_enter();
	if (MESA(depth_read, _texture, 0, 0, origin, size, depth, stencil, why,
			    sizeof(why)) != 0) {
		rw_print("reading the depth of a texture: %s\n", why);
		return NO;
	}
	rw_pipe_leave();
	return YES;
}

/* A view of a texture is another texture over the same memory: here all of its levels and slices,
 * a cube's being its faces, in another format. */
- (id)newTextureViewWithPixelFormat:(NSUInteger)format
{
	return [self newTextureViewWithPixelFormat:format textureType:_shape.type
					    levels:NSMakeRange(0, MAX(_shape.mip_levels, 1u))
					    slices:NSMakeRange(0, MAX(_shape.array_length, 1u) * [self numFaces])];
}

/*
 * THE REST OF WHAT <MTLTexture>, <MTLTextureSPI>, <MTLResource> AND <MTLResourceSPI>
 * REQUIRE: 27 methods with no answer anywhere in this chain before this section. The same
 * three kinds as everywhere else -- served, true by construction, or refused out loud.
 *
 * The two view calls serve a second texture over a part of the first one's memory, as another
 * type, in another format and with a swizzle, through the compiler library's
 * rwa_texture_view_range, which refuses what Metal does.
 *
 * A view asked for without a swizzle keeps its parent's, and one given replaces it: a view of a
 * BGRA view as BGRA reads BGRA again, not RGBA (measured on an M4, macOS 27.0.1).
 */
- (id)newTextureViewWithPixelFormat:(NSUInteger)format
			textureType:(NSUInteger)type
			     levels:(NSRange)levels
			     slices:(NSRange)slices
{
	return [self dtvTextureViewWithPixelFormat:format textureType:type levels:levels
						     slices:slices
						    swizzle:_swizzle];
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)format
			textureType:(NSUInteger)type
			     levels:(NSRange)levels
			     slices:(NSRange)slices
			    swizzle:(MTLTextureSwizzleChannels)swizzle
{
	return [self dtvTextureViewWithPixelFormat:format textureType:type levels:levels
						     slices:slices
						    swizzle:swizzle];
}

/* A view that is not made, and why: once for each reason. Metal's own checks end the program there. */
static void
rw_say_no_view(const char *why)
{
	static NSMutableSet *said;
	static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
	NSString *reason = [NSString stringWithUTF8String:why];
	BOOL first = NO;

	os_unfair_lock_lock(&lock);
	if (said == nil) {
		said = [NSMutableSet new];
	}
	if (reason != nil && [said count] < 64 && ![said containsObject:reason]) {
		[said addObject:reason];
		first = YES;
	}
	os_unfair_lock_unlock(&lock);
	if (first) {
		rw_print("no texture view: %s\n", why);
	}
}

/* The one body both view calls share. */
- (id)dtvTextureViewWithPixelFormat:(NSUInteger)format
			textureType:(NSUInteger)type
			     levels:(NSRange)levels
			     slices:(NSRange)slices
			    swizzle:(MTLTextureSwizzleChannels)swizzle
{
	char why[256] = "";
	/* (a number that does not fit is one no texture has, and stays one) */
	const struct rwa_texture_range range = {
		.pixel_format = (unsigned)MIN(format, (NSUInteger)UINT_MAX),
		.type = (unsigned)MIN(type, (NSUInteger)UINT_MAX),
		.level = (unsigned)MIN(levels.location, (NSUInteger)UINT_MAX),
		.levels = (unsigned)MIN(levels.length, (NSUInteger)UINT_MAX),
		.slice = (unsigned)MIN(slices.location, (NSUInteger)UINT_MAX),
		.slices = (unsigned)MIN(slices.length, (NSUInteger)UINT_MAX),
		.swizzle = { (unsigned)swizzle.red, (unsigned)swizzle.green, (unsigned)swizzle.blue,
			     (unsigned)swizzle.alpha },
	};
	struct rwa_texture *view;

	if (mesa.texture_view_range == NULL) {
		rw_say_no_view("this compiler library has no rwa_texture_view_range, so it is older than "
			       "this driver");
		return nil;
	}
	if ((view = MESA(texture_view_range, _texture, &range, why, sizeof(why))) == NULL) {
		rw_say_no_view(why);
		return nil;
	}
	/* what the application is told of it: the size of its first level, its own levels and slices */
	struct rwa_texture_shape shape = _shape;

	shape.pixel_format = range.pixel_format;
	shape.type = range.type;
	shape.width = MAX(_shape.width >> range.level, 1u);
	shape.height = MAX(_shape.height >> range.level, 1u);
	shape.depth = MAX(_shape.depth >> range.level, 1u);
	shape.mip_levels = range.levels;
	shape.array_length = range.slices / rw_type_faces(range.type);
	{
		DtvMetalTexture *made = [[DtvMetalTexture alloc] initWithDtvDevice:_owner
								      texture:view
										shape:&shape];
		[made dtvSetSwizzle:swizzle];
		/* A view draws into the same memory: if the root is an imported surface,
		 * the view is too, and the run's end moves its seed as well. */
		[made dtvSetImportedSurface:_importedSurface];
		made->_viewRoot = [[self dtvRoot] retain];
		made->_viewOf = [self retain];
		made->_viewLevel = levels.location;
		made->_viewSlice = slices.location;
		return made;
	}
}
- (id)newSharedTextureHandle { return nil; }   /* nothing here is shared between processes */

/* Served out of the shape this texture was made with, which is the only place that
 * knowledge exists: a cube is six faces, everything else is one. */
- (NSUInteger)numFaces { return rw_type_faces(_shape.type); }
/* The swizzle this texture's channels are read with. A texture made from a descriptor has
 * the identity -- nothing reorders its channels, so red reads as red -- and a view answers
 * the one it was made with, which is what the GPU applies when it samples that view.
 * MTLTextureSwizzleChannelsDefault is the identity quadruple. */
- (MTLTextureSwizzleChannels)swizzle
{
	return _swizzle;
}
/* 0 for the identity, as every texture of this driver answered before views had a swizzle, and
 * for any other swizzle Apple's own key: the four channels a byte each, red in the low byte (an
 * M4 answers 0x5020304 for (B,G,R,A) and 0x1020202 for (R,R,R,One), measured on macOS 27.2). Apple
 * answers 0x5040302 for the identity; this driver keeps 0 there so that no texture made before
 * this change keys differently now. */
- (unsigned int)swizzleKey
{
	if (_swizzle.red == MTLTextureSwizzleRed && _swizzle.green == MTLTextureSwizzleGreen &&
	    _swizzle.blue == MTLTextureSwizzleBlue && _swizzle.alpha == MTLTextureSwizzleAlpha) {
		return 0;
	}
	return (unsigned int)_swizzle.red | (unsigned int)_swizzle.green << 8 |
	       (unsigned int)_swizzle.blue << 16 | (unsigned int)_swizzle.alpha << 24;
}
/* What this texture was made from: the texture a view was asked of, the buffer a texture was made on, and nil
 * for one with memory of its own (or a surface's), which is what Metal answers. After Project Malum a3da585, MIT. */
- (id)rootResource { return _viewOf != nil ? _viewOf : _copiedFromBuffer; }

/*
 * True by construction, and each is a sentence about this driver rather than a shrug:
 *
 *   - nothing aliases: the question is about a heap's memory given twice (after -makeAliasable;
 *     here a heap accounts sizes but shares no memory). A view and what it views do share
 *     theirs, and Metal's own answer for those two is NO as well (measured on an M4, macOS 27.0.1);
 *   - nothing is compressed: the library allocates surfaces with no lossless-compression
 *     metadata, so there is no compression and nothing to feed back;
 *   - nothing is sparse: there is no tail, so its size and its first mipmap are zero;
 *   - nothing is a drawable: a texture of this driver never comes from a CAMetalLayer, it is
 *     the attachment a pass draws into and -getBytes: reads back;
 *   - nothing is purgeable or incomplete, for the reason written over the buffer's pair.
 */
- (BOOL)doesAliasResource:(id)resource { (void)resource; return NO; }
- (BOOL)doesAliasAnyResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return NO;
}
- (BOOL)doesAliasAllResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return NO;
}
- (BOOL)isCompressed             { return NO; }
- (NSInteger)compressionFeedback { return 0; }
- (BOOL)isSparse                 { return NO; }
- (NSUInteger)firstMipmapInTail  { return 0; }
- (NSUInteger)tailSizeInBytes    { return 0; }
- (BOOL)isShareable              { return NO; }
/* Core Image asks: it draws upside down into a texture that is of no layer (after Pectin 623e4d1, MIT) */
- (BOOL)isDrawable               { return _drawable; }
- (BOOL)isComplete               { return rw_runs_done(); }
- (void)waitUntilComplete        { rw_runs_wait(); }
- (BOOL)isPurgeable              { return NO; }
- (NSUInteger)protectionOptions  { return 0; }
- (NSUInteger)unfilteredResourceOptions { return [self resourceOptions]; }
/* Zero is "not rotated": this texture is not a rotated view of a display surface, which is
 * the only thing in Metal that sets this. */
- (NSUInteger)rotation { return 0; }
/*
 * The identifier a Metal 3 application writes into an argument buffer itself, with no encoder.
 * Argument buffers are served here through MTLArgumentEncoder alone: the encoder records which
 * texture is at which id of which buffer, the draw or the dispatch binds what was recorded, and
 * no shader reads the bytes (DtvMetalArgumentEncoder, at the end of this file). The compiler
 * library has no bindless handle for a shader to follow, so there is no identifier to give; zero
 * is the one value that cannot be mistaken for a resource, and it is said once because a caller
 * that asks is about to write it into a buffer a shader reads.
 */
- (MTLResourceID)gpuResourceID
{
	MTLResourceID resourceID = { 0 };

	RW_ONCE("a GPU resource ID was asked of a texture; this driver has no bindless "
		"handles, and argument buffers only through an encoder, so it answers zero\n");
	return resourceID;
}
- (NSUInteger)gpuHandle { return 0; }
/* Whose allocation this is for the kernel's accounting. We never tell the kernel, so the
 * true answer is this process until somebody says otherwise, and then it is what they said. */
- (int)responsibleProcess
{
	return _responsibleProcess != 0 ? _responsibleProcess : getpid();
}
- (void)setResponsibleProcess:(int)pid { _responsibleProcess = pid; }

@end

@implementation DtvMetalYCbCrTexture

- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device
		       descriptor:(MTLTextureDescriptor *)descriptor
			  surface:(IOSurfaceRef)surface
{
	const struct rwa_texture_shape shape = {
		.pixel_format = (unsigned)[descriptor pixelFormat],
		.type = (unsigned)[descriptor textureType],
		.width = (unsigned)[descriptor width],
		.height = (unsigned)[descriptor height],
		.depth = 1,
		.array_length = 1,
		.mip_levels = 1,
		.sample_count = 1,
		.usage = (unsigned)[descriptor usage],
	};
	char why[256] = "";

	self = [super initWithDtvDevice:device texture:NULL shape:&shape];
	if (self == nil) {
		return nil;
	}
	_target = [[DtvYCbCrTarget alloc] initWithDevice:(id)device surface:surface descriptor:descriptor why:why
						    size:sizeof(why)];
	if (surface != NULL) {
		_surface = (IOSurfaceRef)CFRetain(surface);
	}
	if (_target == nil) {
		/* a texture all the same: SkyLight ends WindowServer when it gets none */
		RW_AGAIN("nothing will be drawn into a recording's surface: %s\n", why);
	}
	return self;
}

- (void)dealloc
{
	[_target release];
	if (_surface != NULL) {
		CFRelease(_surface);
	}
	[super dealloc];
}

- (id)iosurface { return (id)_surface; }

/* Bytes and views are of one format, which this has not; no GPU gives them of such a texture either. */
- (void)dtvRefuse
{
	RW_ONCE("a render target of two planes was asked for its bytes or for a view, which it has not\n");
}
- (void)dtvWriteRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
	     withBytes:(const void *)bytes bytesPerRow:(NSUInteger)stride
{
	(void)region; (void)level; (void)slice; (void)bytes; (void)stride;
	[self dtvRefuse];
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)stride bytesPerImage:(NSUInteger)image
      fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
{
	(void)bytes; (void)stride; (void)image; (void)region; (void)level; (void)slice;
	[self dtvRefuse];
}
- (BOOL)dtvReadDepth:(float *)depth stencil:(uint8_t *)stencil fromRegion:(MTLRegion)region
{
	(void)depth; (void)stencil; (void)region;
	[self dtvRefuse];
	return NO;
}
- (id)dtvTextureViewWithPixelFormat:(NSUInteger)format textureType:(NSUInteger)type levels:(NSRange)levels
			     slices:(NSRange)slices swizzle:(MTLTextureSwizzleChannels)swizzle
{
	(void)format; (void)type; (void)levels; (void)slices; (void)swizzle;
	[self dtvRefuse];
	return nil;
}

@end

static DtvMetalYCbCrTexture *
rw_ycbcr_texture(id texture)
{
	return texture != nil && rw_ycbcr_mode() && [texture isKindOfClass:[DtvMetalYCbCrTexture class]] ? texture : nil;
}

/* What a draw or a dispatch samples for `texture`: itself, or the picture of a target of two planes, with the surface
 * loaded into it by this command buffer first. */
static id
rw_ycbcr_sampled(id texture, id commandBuffer)
{
	DtvMetalYCbCrTexture *planes = rw_ycbcr_texture(texture);

	return planes == nil ? texture : [planes->_target pictureToSample:commandBuffer];
}

@implementation DtvMetalSampler

- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device
			      sampler:(struct rwa_sampler *)sampler
			   descriptor:(id)descriptor
{
	/* the initialiser AGXA11FamilySampler sends to super; the descriptor is passed on
	 * because the base keeps it and the pipeline-state assertions taught us not to send
	 * nil to one of these */
	self = [super initWithDevice:device samplerDescriptor:descriptor];
	if (self == nil) {
		MESA_VOID(sampler_destroy, sampler);
		return nil;
	}
	_sampler = sampler;
	return self;
}

- (void)dealloc
{
	if (_sampler != NULL) {
		rw_destroy(RW_A_SAMPLER, _sampler);
	}
	for (unsigned i = 0; i < _clampedCount; i++) {
		rw_destroy(RW_A_SAMPLER, _clamped[i].sampler);
	}
	[super dealloc];
}

- (struct rwa_sampler *)mesaSampler { return _sampler; }

- (void)setDtvState:(const struct rwa_sampler_state *)state { _state = *state; }

/*
 * This sampler with an encoder's own LOD range, -setFragmentSamplerState:lodMinClamp:lodMaxClamp:atIndex:,
 * which used to be dropped. It is how a pass reads one level of a texture while it renders into the next:
 * the window server's variable blur downsamples level n-1 into level n of one texture with the clamp at
 * n-1, and without it the sample took its level from the derivatives -- the level being written -- and
 * the blur under Darwin 26's navigation bars came out in stair-stepped blocks (runs glass3, glass4).
 */
- (struct rwa_sampler *)mesaSamplerWithLodMin:(float)lodMin max:(float)lodMax
{
	char why[256] = "";

	if (lodMin == _state.lod_min && lodMax == _state.lod_max) {
		return _sampler;
	}
	for (unsigned i = 0; i < _clampedCount; i++) {
		if (_clamped[i].min == lodMin && _clamped[i].max == lodMax) {
			return _clamped[i].sampler;
		}
	}
	struct rwa_sampler_state state = _state;
	state.lod_min = lodMin;
	state.lod_max = lodMax;
	struct rwa_sampler *sampler = MESA(sampler_create, [(DtvMetalDevice *)[self device] mesaDevice], &state,
					   why, sizeof(why));
	if (sampler == NULL) {
		RW_ONCE("a sampler with an encoder's LOD clamps: %s; the sampler's own range is used\n", why);
		return _sampler;
	}
	if (_clampedCount == sizeof(_clamped) / sizeof(_clamped[0])) {
		MESA_VOID(sampler_destroy, _clamped[0].sampler);
		memmove(&_clamped[0], &_clamped[1], sizeof(_clamped[0]) * (_clampedCount - 1));
		_clampedCount--;
	}
	_clamped[_clampedCount].min = lodMin;
	_clamped[_clampedCount].max = lodMax;
	_clamped[_clampedCount].sampler = sampler;
	_clampedCount++;
	return sampler;
}

@end

@implementation DtvMetalDepthStencilState

- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device
				state:(struct rwa_depth_stencil *)state
			   descriptor:(MTLDepthStencilDescriptor *)descriptor
{
	/* The base class's own designated initialiser, which validates the descriptor,
	 * sends `init` to super and fills _device and _label (0x181a29b38). The descriptor
	 * is handed on for the same reason the sampler's is: the base reads it, and a nil
	 * there is reported by Apple's own validation. */
	self = [super initWithDevice:device depthStencilDescriptor:descriptor];
	if (self == nil) {
		MESA_VOID(depth_stencil_destroy, state);
		return nil;
	}
	_state = state;

	/*
	 * The four answers <MTLDepthStencilStateSPI> requires and the base class gives as
	 * NO (nil-stubs at 0x181b1b5e0 and its neighbours). They are the only methods of
	 * this object that are a statement about what it will do, so they are derived from
	 * the descriptor rather than left at a default that would be false for every state
	 * that writes anything.
	 *
	 * "Reads" means the test consults the buffer: MTLCompareFunctionAlways consults
	 * nothing, anything else does. For the stencil an operation other than Keep also
	 * reads it, because incrementing or inverting a value means fetching it first.
	 */
	MTLStencilDescriptor *faces[2] = { [descriptor frontFaceStencil],
					   [descriptor backFaceStencil] };

	_writesDepth = [descriptor isDepthWriteEnabled];
	_readsDepth = [descriptor depthCompareFunction] != MTLCompareFunctionAlways;
	for (unsigned i = 0; i < 2; i++) {
		MTLStencilDescriptor *f = faces[i];
		BOOL keeps;

		if (f == nil) {
			continue;   /* null_resettable, so this is Metal's default: no stencil */
		}
		keeps = [f stencilFailureOperation] == MTLStencilOperationKeep &&
			[f depthFailureOperation] == MTLStencilOperationKeep &&
			[f depthStencilPassOperation] == MTLStencilOperationKeep;
		if ([f stencilCompareFunction] != MTLCompareFunctionAlways || !keeps) {
			_readsStencil = YES;
		}
		if (!keeps && [f writeMask] != 0) {
			_writesStencil = YES;
		}
	}
	return self;
}

- (void)dealloc
{
	if (_state != NULL) {
		rw_destroy(RW_A_DEPTH_STENCIL, _state);
	}
	[super dealloc];
}

- (struct rwa_depth_stencil *)mesaDepthStencil { return _state; }

- (BOOL)readsDepth    { return _readsDepth; }
- (BOOL)writesDepth   { return _writesDepth; }
- (BOOL)readsStencil  { return _readsStencil; }
- (BOOL)writesStencil { return _writesStencil; }

@end

@implementation DtvMetalComputePipeline

- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device
			     compute:(struct rwa_compute *)compute
				info:(const struct rwa_compute_info *)info
			  descriptor:(id)descriptor
				name:(NSString *)name
{
	/* _MTLComputePipelineState's designated initialiser is the one AGX sends to super
	 * (0x2092477e0 -> 0x181a2e068). The descriptor must not be nil: the base asserts on
	 * that at its own line 1504, and the first version of this passed nil and was killed
	 * by it. */
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		MESA_VOID(compute_destroy, compute);
		return nil;
	}
	_owner = device;
	_compute = compute;
	_info = *info;
	/* The two names, kept here because nothing else keeps them: what a compute dispatch's
	 * trace line has to say is which kernel ran, and the function object and the descriptor
	 * are both the caller's. `label` is optional in MTLComputePipelineDescriptor and may be
	 * nil, and a descriptor class that does not answer -label at all is asked rather than
	 * assumed (rw_tolerant_signature answers a missing one with 0). */
	_name = [name copy];
	if ([descriptor respondsToSelector:@selector(label)]) {
		_label = [[descriptor label] copy];
	}
	/* and the same for a kernel with a set, for the same reason */
	if (_info.argbuf_mask != 0) {
		RW_ONCE("a compute pipeline declares argument buffers at Metal buffer indices "
			"%#x; their members are bound from what an MTLArgumentEncoder "
			"recorded\n", _info.argbuf_mask);
	}
	return self;
}

- (void)dealloc
{
	if (_compute != NULL) {
		MESA_VOID(compute_destroy, _compute);
	}
	[_name release];
	[_label release];
	[super dealloc];
}

- (const char *)dtvName
{
	const char *as = _name != nil ? [_name UTF8String] : NULL;

	return as != NULL ? as : "?";
}

- (const char *)dtvLabel
{
	const char *as = _label != nil ? [_label UTF8String] : NULL;

	return as != NULL ? as : "-";
}

- (struct rwa_compute *)compute
{
	return _compute;
}

/* The three the base class answers with nothing at all (docs/metal.md 10.8), so they can
 * only come from whoever compiled the shader -- which is why the contract carries them. */
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _info.max_threads_per_group; }
- (NSUInteger)threadExecutionWidth          { return _info.thread_execution_width; }
- (NSUInteger)staticThreadgroupMemoryLength { return _info.static_shared_bytes; }

- (id)device { return _owner; }

- (void)dtvSetLinked:(NSArray *)linked
{
	[_linked release];
	_linked = [linked retain];
}

- (id)functionHandleWithFunction:(id)function
{
	return rw_function_handle(_owner, _linked, function);
}

- (id)newVisibleFunctionTableWithDescriptor:(id)descriptor
{
	NSUInteger count = [descriptor respondsToSelector:@selector(functionCount)] ? [descriptor functionCount] : 0;
	return [[DtvMetalVisibleFunctionTable alloc] initWithDevice:_owner count:count];
}

@end

@implementation DtvMetalFunctionHandle

- (instancetype)initWithDevice:(id)device function:(id)function handle:(uint64_t)handle
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_function = [function retain];
		_handle = handle;
	}
	return self;
}

- (void)dealloc
{
	[_device release];
	[_function release];
	[super dealloc];
}

- (uint64_t)dtvHandle             { return _handle; }
- (id)device                         { return _device; }
- (NSString *)name                   { return [_function name]; }
- (NSUInteger)functionType           { return [_function functionType]; }
- (MTLResourceID)gpuResourceID       { return (MTLResourceID){ ._impl = _handle }; }

@end

@implementation DtvMetalVisibleFunctionTable

- (instancetype)initWithDevice:(id)device count:(NSUInteger)count
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_count = count;
		/* eight bytes a handle, zero (no function) until one is set */
		_buffer = [device newBufferWithLength:MAX(count, 1) * 8 options:0];
		if (_buffer != nil) {
			memset([_buffer contents], 0, MAX(count, 1) * 8);
		}
	}
	return self;
}

- (void)dealloc
{
	[_buffer release];
	[_device release];
	[_label release];
	[super dealloc];
}

- (id)dtvBuffer                   { return _buffer; }
- (id)device                         { return _device; }
- (NSString *)label                  { return _label; }
- (void)setLabel:(NSString *)label   { [_label release]; _label = [label copy]; }
- (MTLResourceID)gpuResourceID       { return (MTLResourceID){ ._impl = (uint64_t)(uintptr_t)self }; }
- (NSUInteger)allocatedSize          { return _count * 8; }

- (void)setFunction:(id)function atIndex:(NSUInteger)index
{
	if (index >= _count || _buffer == nil) {
		return;
	}
	uint64_t handle = [function respondsToSelector:@selector(dtvHandle)] ? [function dtvHandle] : 0;
	((uint64_t *)[_buffer contents])[index] = handle;
}

- (void)setFunctions:(const id *)functions withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFunction:functions[i] atIndex:range.location + i];
	}
}

@end

@implementation DtvMetalBinaryArchive

+ (void)load
{
	Protocol *p = objc_getProtocol("MTLBinaryArchive");

	if (p != NULL && !class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
		rw_print("class_addProtocol(MTLBinaryArchive) refused\n");
	}
}

- (instancetype)initWithDevice:(DtvMetalDevice *)device
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
	}
	return self;
}

- (void)dealloc
{
	[_label release];
	[_device release];
	[super dealloc];
}

- (id)device                       { return _device; }
- (NSString *)label                { return _label; }
- (void)setLabel:(NSString *)label { [_label release]; _label = [label copy]; }
- (BOOL)dtvFilled                  { return _filled; }

- (BOOL)addRenderPipelineFunctionsWithDescriptor:(id)descriptor error:(NSError **)error
{
	(void)descriptor;
	_filled = YES;
	if (error != NULL) {
		*error = nil;
	}
	return YES;
}

- (BOOL)addComputePipelineFunctionsWithDescriptor:(id)descriptor error:(NSError **)error
{
	(void)descriptor;
	_filled = YES;
	if (error != NULL) {
		*error = nil;
	}
	return YES;
}

- (BOOL)addTileRenderPipelineFunctionsWithDescriptor:(id)descriptor error:(NSError **)error
{
	(void)descriptor;
	_filled = YES;
	if (error != NULL) {
		*error = nil;
	}
	return YES;
}

- (BOOL)addFunctionWithDescriptor:(id)descriptor library:(id)library error:(NSError **)error
{
	(void)descriptor;
	(void)library;
	_filled = YES;
	if (error != NULL) {
		*error = nil;
	}
	return YES;
}

- (BOOL)serializeToURL:(id)url error:(NSError **)error
{
	(void)url;
	if (error != NULL) {
		*error = nil;
	}
	return YES;
}

@end

@implementation DtvMetalRenderPipeline

- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device
			       render:(struct rwa_render *)render
				 info:(const struct rwa_render_info *)info
			   descriptor:(id)descriptor
{
	/* the initialiser AGXA11FamilyRenderPipeline sends to super (0x181a294dc), and a real
	 * descriptor, for the reason the compute one learned at its own line 1504 */
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		MESA_VOID(render_destroy, render);
		return nil;
	}
	_owner = device;
	_render = render;
	_info = *info;
	snprintf(_names, sizeof(_names), "%s/%s", [[[descriptor vertexFunction] name] UTF8String] ?: "-",
	         [[[descriptor fragmentFunction] name] UTF8String] ?: "-");
	{
		NSString *label = [descriptor label];
		const char *text = label != nil ? [label UTF8String] : "";
		uint32_t h = 2166136261u;

		snprintf(_traceLabel, sizeof(_traceLabel), "%s", text[0] != '\0' ? text : "-");
		rw_blend_text(_traceBlend, sizeof(_traceBlend), descriptor);

		for (const char *c = text; *c; c++) {
			h = (h ^ (uint8_t)*c) * 16777619u;
		}
		_bisectGroup = h % RW_BISECT_GROUPS;
		/* with boot-arg dtvmetal_bisect_group=G, only group G's pipelines, split again by the hash's next digit */
		if (rw_bisect_within() >= 0) {
			_bisectGroup = (unsigned)rw_bisect_within() == _bisectGroup ? (h / RW_BISECT_GROUPS) % RW_BISECT_GROUPS :
			    RW_BISECT_GROUPS;
		}
		/* with boot-arg dtvmetal_bisect_names=a,b,c: phase k is the pipelines whose label contains the k-th name */
		{
			char names[1024] = { 0 }, *at;
			size_t size = sizeof(names) - 1;

			(void)size; (void)at; (void)names;
			if (*rw_bisect_names()) {
				unsigned k = 0;
				const char *name = rw_bisect_names(), *end;

				_bisectGroup = 1000;
				for (; *name && *name != ' '; k++) {
					for (end = name; *end && *end != ',' && *end != ' '; end++) {
					}
					if (end > name) {
						char want[128] = { 0 };

						memcpy(want, name, MIN((size_t)(end - name), sizeof(want) - 1));
						if (strstr(text, want) != NULL) {
							_bisectGroup = k;
							break;
						}
					}
					name = *end == ',' ? end + 1 : end;
				}
			}
		}
		if (rw_bisect_start() != 0) {
			rw_print("bisect: group %u: %s\n", _bisectGroup, text);
		}
	}
	if (info->generated_vertex_stage) {
		rw_print("this pipeline's vertex stage was generated, so what it "
		         "draws is the fragment shader over the whole attachment\n");
	}
	/* The first pipeline of this process whose shaders declare an ARGUMENT BUFFER, named
	 * once: every measurement this port has of argument buffers is on the host, and this
	 * line is how a boot says a pipeline with a set was built at all. The indices matter
	 * because the draw binds nothing of that set out of the buffer table -- it binds what
	 * the encoder recorded for whatever buffer is bound there. */
	if (info->vertex_argbuf_mask != 0 || info->fragment_argbuf_mask != 0) {
		RW_ONCE("a render pipeline declares argument buffers: the vertex stage at "
			"Metal buffer indices %#x and the fragment stage at %#x. Their members "
			"are bound from what an MTLArgumentEncoder recorded, and a buffer "
			"bound there that nobody encoded is refused by name\n",
			info->vertex_argbuf_mask, info->fragment_argbuf_mask);
	}
	return self;
}

- (void)dealloc
{
	if (_render != NULL) {
		MESA_VOID(render_destroy, _render);
	}
	[super dealloc];
}

- (struct rwa_render *)render { return _render; }

- (void)dtvSetLinked:(NSArray *)linked
{
	[_linked release];
	_linked = [linked retain];
}

/* a render pipeline's handles and tables are its fragment stage's (the stage that links) */
- (id)functionHandleWithFunction:(id)function stage:(NSUInteger)stage
{
	(void)stage;
	return rw_function_handle(_owner, _linked, function);
}

- (id)newVisibleFunctionTableWithDescriptor:(id)descriptor stage:(NSUInteger)stage
{
	(void)stage;
	NSUInteger count = [descriptor respondsToSelector:@selector(functionCount)] ? [descriptor functionCount] : 0;
	return [[DtvMetalVisibleFunctionTable alloc] initWithDevice:_owner count:count];
}
- (BOOL)writesDepth           { return _info.fragment_writes_depth != 0; }
- (unsigned)vertexStreamMask  { return _info.vertex_stream_mask; }
- (unsigned)vertexStreamCount { return _info.vertex_streams; }
- (unsigned)vertexElementCount { return _info.vertex_attribute_count; }
- (unsigned)vertexElementAttribute:(unsigned)index
{
	unsigned n = sizeof(_info.vertex_attribute_index) /
		     sizeof(_info.vertex_attribute_index[0]);

	/* ~0u and not 0 for an index past the end: attribute 0 is a real answer, and a
	 * caller that asked for element 5 of a pipeline with two would otherwise read the
	 * mapping as if it had five. */
	return index < _info.vertex_attribute_count && index < n
	    ? _info.vertex_attribute_index[index] : ~0u;
}
- (id)device                  { return _owner; }

/* The base class answers this one with `mov x0, #0; ret` (0x181b0eee0), and a zero would read
 * as "no threads"; the number is the one the compiler library reports for a compiled stage. */
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (BOOL)threadgroupSizeMatchesTileSize      { return NO; }
- (NSUInteger)imageblockSampleLength        { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dimensions
{
	(void)dimensions;
	return 0;
}

/* The last two of <MTLRenderPipelineStateSPI> that nothing in this chain answered. Shader
 * debug information is what Metal's own debugger reads out of a pipeline built with it;
 * there is none here, and nil is the answer Apple's driver gives for a pipeline that was
 * built without it, so the caller already has this path. */
- (id)newVertexShaderDebugInfo   { return nil; }
- (id)newFragmentShaderDebugInfo { return nil; }

@end

@implementation DtvMetalWork
/*
 * Metal's command buffers keep what was encoded alive until it has run ("retained references"): CoreAnimation
 * releases a texture as soon as its draw is encoded. Unretained, such a texture was freed before the commit ran
 * the draw, and backboardd died sending -mesaTexture to whatever took its memory (an OS_dispatch_data).
 */
#define RW_EACH_ID(f) do { \
	f(pipeline); f(render); f(depth); f(depthStencilState); f(indexBuffer); f(blitFrom); f(blitTo); \
	f(indirectBuffer); f(visibilityBuffer); \
	for (unsigned k_ = 0; k_ < 8; k_++) { f(color[k_]); } \
	for (unsigned k_ = 0; k_ < RW_MAX_BUFFERS; k_++) { f(vertexBuffers[k_]); f(buffers[k_]); f(textures[k_]); f(samplers[k_]); } \
} while (0)
#define RW_RETAIN(x) [x retain]
#define RW_RELEASE(x) [x release]
/*
 * The textures the GPU writes for this work: those a blit fills, a draw's colour attachments, and those a kernel
 * stores into. The last were left out until Core Image drew its icons by compute: each result stayed in our copy of
 * the IOSurface and the surface stayed empty (Q180). Asked of the library without its lock: the answer is the
 * shader's and never changes, and -commit asks while the submission thread may hold the lock for a whole run.
 */
- (unsigned)dtvWrittenTextures:(id *)out
{
	unsigned n = 0;

	if (blit != 0) {
		out[n++] = blitTo;
	} else if (pipeline != nil) {
		unsigned mask = mesa.compute_textures_written != NULL
		    ? mesa.compute_textures_written([pipeline compute]) : 0;

		for (unsigned i = 0; i < textureCount && i < RW_MAX_BUFFERS; i++) {
			if ((mask >> i) & 1u) {
				out[n++] = textures[i];
			}
		}
	} else {
		for (unsigned i = 0; i < colorCount && i < 8; i++) {
			out[n++] = color[i];
		}
	}
	return n;
}
- (void)retainResources
{
	if (!retained) {
		RW_EACH_ID(RW_RETAIN);
		retained = YES;
	}
}
- (void)dealloc
{
	if (retained) {
		RW_EACH_ID(RW_RELEASE);
	}
	[super dealloc];
}
@end

/*
 * THE SLOT EVERY COMMAND BUFFER TAKES FROM THE QUEUE, AND WHY IT HAS TO BE GIVEN BACK.
 *
 * -[_MTLCommandBuffer initWithQueue:retainedReferences:synchronousDebugMode:] -- the
 * designated initialiser this driver's command buffer calls, because docs/metal.md 10.13
 * says to call the real one -- does this, at 0x181a1ea14 and on:
 *
 *     ldr  x8, [x19, _MTLCommandBuffer._queue]
 *     ldr  x0, [x8, _MTLCommandQueue._commandBufferSemaphore]
 *     mov  x1, #-1                       ; DISPATCH_TIME_FOREVER
 *     bl   dispatch_semaphore_wait
 *
 * and just before it sets _MTLCommandBuffer._needsCommandBufferSemaphoreSignal to 1. The
 * semaphore is made in -[_MTLCommandQueue initWithDevice:descriptor:] (0x181a1d1fc), which
 * reads maxCommandBufferCount off the descriptor (0x181a1d268) and refuses zero; the
 * default for MTLCommandQueueDescriptor is 64. Every ivar name above is the cache's own
 * (`ipsw dyld a2s`: OBJC_IVAR_$__MTLCommandQueue._commandBufferSemaphore,
 * OBJC_IVAR_$__MTLCommandBuffer._needsCommandBufferSemaphoreSignal), not a guess.
 *
 * So each command buffer takes one of 64 slots AND OWES A SIGNAL -- that ivar is Apple's
 * own name for the debt. In Apple's driver something on the completion path pays it. This
 * driver has no completion path at all: it overrides -commit and -waitUntilCompleted and
 * never calls -enqueueCommandBuffer:, -commitCommandBuffer:wake: or any of the rest, so
 * nothing in Metal will ever pay it for us. The 65th -commandBuffer then waits for ever.
 *
 * MEASURED, not reasoned: logs/114823-run.log. A test that made 64 command buffers (one
 * per shader of an 8x8 mosaic) blocked on the 65th inside -[MTLCommandQueue commandBuffer]
 * and stayed blocked for four minutes, with a heartbeat thread proving the process alive.
 * It is not a test bug: an application makes a command buffer per frame, so this driver
 * would hang anything that drew for a couple of seconds.
 *
 * The debt is paid at -commit, and that is a choice with a reason. Metal holds the slot
 * until the buffer completes; here -commit IS the completion -- the recorded work runs
 * inside it and -waitUntilCompleted only fences -- so holding it any longer would throttle
 * an application for a wait this driver does not have. A buffer that is never committed
 * pays at -dealloc instead, which is the case Apple's flag exists for.
 *
 * Both are done through the runtime by ivar NAME, and a name that is not there is said out
 * loud rather than worked around: on a Darwin whose Metal keeps this differently, the right
 * answer is to find out, not to run with a queue that silently blocks at 64.
 */
static dispatch_semaphore_t
dtv_queue_semaphore(id queue)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		Class base = objc_getClass("_MTLCommandQueue");

		looked = YES;
		ivar = base != Nil ? class_getInstanceVariable(base, "_commandBufferSemaphore")
				   : NULL;
		if (ivar == NULL) {
			rw_print("_MTLCommandQueue has no "
			         "_commandBufferSemaphore in this Metal, so the slot every "
			         "command buffer takes cannot be given back and this queue "
			         "will block on its maxCommandBufferCount'th buffer\n");
		}
	}
	return ivar != NULL ? (dispatch_semaphore_t)object_getIvar(queue, ivar) : nil;
}

/* Where a queue's completion queue lives: Apple's own _MTLCommandQueue._completionQueue,
 * found by NAME for the same reason the semaphore above is -- the base class already has
 * the getter for it, and a second copy in this file would mean a queue built from a
 * descriptor that carried one reading back as nil. A Metal without the ivar is said out
 * loud once and falls back to this driver's own field. */
static Ivar
dtv_completion_ivar(void)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		Class base = objc_getClass("_MTLCommandQueue");

		looked = YES;
		ivar = base != Nil ? class_getInstanceVariable(base, "_completionQueue") : NULL;
		if (ivar == NULL) {
			rw_print("_MTLCommandQueue has no _completionQueue in this "
			         "Metal, so -setCompletionQueue: keeps the queue in this driver's "
			         "own field instead of the one Apple's getter reads\n");
		}
	}
	return ivar;
}

/* Apple's own "this buffer still owes a signal" flag, cleared when we pay, so that its
 * bookkeeping and ours cannot disagree about a debt that has been settled. */
static void
dtv_clear_semaphore_debt(id commandBuffer)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		Class base = objc_getClass("_MTLCommandBuffer");

		looked = YES;
		ivar = base != Nil ?
		    class_getInstanceVariable(base, "_needsCommandBufferSemaphoreSignal") : NULL;
	}
	if (ivar != NULL) {
		*(unsigned char *)((char *)commandBuffer + ivar_getOffset(ivar)) = 0;
	}
}

/* dtvmetal_fence: how many command buffers of a queue may be encoded and not have ended */
#define RW_FENCE_FLIGHTS 3

static int rw_async_mode(void);

/* One slot in a queue's enqueue-order list (owned by _orderLock). buffer is NOT retained while
 * uncommitted (-dealloc removes it); once committed, work retains buffer until its run ends. */
struct rw_cb_entry {
	DtvMetalCommandBuffer *buffer;
	BOOL committed;
	void (^work)(void);
	struct rw_cb_entry *prev, *next;
};

@implementation DtvMetalCommandQueue {
	DtvMetalDevice *_owner;
	NSUInteger _outstanding;        /* buffers of this queue that still hold a slot */
	NSUInteger _made, _returned;
	/* What <MTLCommandQueueSPI> keeps about a queue and this driver cannot act on: the
	 * two priorities are remembered so that a caller reading back what it set is not
	 * lied to, and -setCompletionQueue: explains the third below. */
	NSUInteger _gpuPriority, _backgroundGPUPriority;
	dispatch_queue_t _completionQueue;   /* only used when Apple's own ivar is missing */
	dispatch_semaphore_t _flights;       /* dtvmetal_fence: the buffers that may still run and not have ended */
	pthread_mutex_t _orderLock;
	struct rw_cb_entry *_orderHead, *_orderTail;
	BOOL _syncRunning;              /* dtvmetal_async=0: a thread is draining committed heads */
	pthread_t _syncRunner;
}

- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device descriptor:(id)descriptor
{
	/* The initialiser IOGPUMetalCommandQueue itself sends to super (0x1ec16dabc). The
	 * descriptor is not optional: the base validates it at its own line 137 and the first
	 * version of this passed nil and was killed by that assertion. */
	self = [super initWithDevice:device descriptor:descriptor];
	if (self == nil) {
		return nil;
	}
	_owner = device;
	_flights = dispatch_semaphore_create(RW_FENCE_FLIGHTS);
	pthread_mutex_init(&_orderLock, NULL);
	/* Said at birth and once: this number is how many command buffers may exist at a
	 * time before -commandBuffer blocks, and until this driver returned the slot it was
	 * also how many this process could ever make. */
	rw_print("this queue takes %lu command buffers at a time "
	         "(maxCommandBufferCount), and each one waits on the queue's semaphore in "
	         "-[_MTLCommandBuffer initWithQueue:...]; this driver gives the slot back at "
	         "-commit%s\n", (unsigned long)[self maxCommandBufferCount],
	         dtv_queue_semaphore(self) != nil ? "" :
	         ", EXCEPT that the semaphore was not found and it cannot");
	return self;
}

- (id)device { return _owner; }
- (dispatch_semaphore_t)dtvFlights { return _flights; }

/* What the queue itself thinks, for a test that wants the number rather than the
 * inference: how many command buffers of this queue still hold one of those slots. */
- (NSUInteger)dtvOutstandingCommandBuffers { return _outstanding; }
- (NSUInteger)dtvCommandBuffersMade        { return _made; }

/* atomic: with dtvmetal_async the slot comes back on the submission thread while another takes one */
- (void)dtvTookSlot
{
	__atomic_add_fetch(&_outstanding, 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(&_made, 1, __ATOMIC_RELAXED);
}

- (void)dtvReturnedSlot
{
	NSUInteger held = __atomic_load_n(&_outstanding, __ATOMIC_RELAXED);

	while (held > 0 &&
	       !__atomic_compare_exchange_n(&_outstanding, &held, held - 1, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
	__atomic_add_fetch(&_returned, 1, __ATOMIC_RELAXED);
}

- (id)commandBuffer
{
	return [[[DtvMetalCommandBuffer alloc] initWithDtvQueue:self] autorelease];
}

- (id)commandBufferWithUnretainedReferences
{
	return [self commandBuffer];
}

- (void)insertDebugCaptureBoundary { }

/*
 * THE TWO METHODS THE SYSTEM NAMED, AND WHAT THEY REALLY ARE.
 *
 * With metal=1 and launchd running, backboardd and mediaserverd sent this queue
 * -setGPUPriority: 58 times and -setCompletionQueue: 30 times in a hundred seconds, and
 * every one of them killed the daemon that sent it (logs/130132-run.log). Neither is in any
 * public header: both are required members of <MTLCommandQueueSPI>, which is declared in
 * AGXMetalA11.bundle and therefore does not exist in any process on this phone -- so
 * objc_getProtocol cannot be asked what this class owes, and the list was read out of the
 * cache instead (tools/metal/protometh.py, tools/metal/owes.py).
 *
 * -setGPUPriority: (B24@0:8Q16 -- NSUInteger in, BOOL out) is NOT bookkeeping.
 * -[IOGPUMetalCommandQueue setGPUPriority:] (0x1ec174cb8) calls _validateGPUPriority
 * (0x1ec178f74) and then -_setGPUPriority:backgroundPriority: (0x1ec178eec), which packs
 * the foreground and background numbers into a three-word request and hands it to the
 * kernel's own command-queue object (_IOGPUCommandQueueSetPriorityAndBackground); only if
 * the kernel accepts does it write the two ivars that -getGPUPriority reads back. So the
 * number is read by the GPU's scheduler, and the ivar is just a cache of what the scheduler
 * agreed to. The validation is worth copying exactly: anything above 5 is refused and 3 is
 * refused for a foreground queue -- "priority (%d) is not valid for foreground" is the
 * cache's own string -- and it only REPORTS, it does not stop the call, which is why
 * Apple's BOOL is the kernel's answer and not the validator's.
 *
 * This driver has one ring and one priority. Every command buffer goes to the kernel's
 * single msm ring in the order it was committed, and there is no second queue to be ahead
 * of; so there is nothing here to tell, and the honest answer is to remember the number,
 * report it back, and say once that it changes nothing.
 */
- (BOOL)setGPUPriority:(NSUInteger)priority
{
	if (priority > 5 || priority == 3) {
		RW_ONCE("GPU priority %lu is outside what Apple's own "
			"_validateGPUPriority allows (0..5, and 3 is the background-only "
			"one); it is remembered as asked, like Apple's own path, which "
			"reports such a value and carries on\n", (unsigned long)priority);
	}
	RW_ONCE("a GPU priority of %lu was asked for; this driver has one ring "
		"and one priority, so the number is remembered and reported back but nothing "
		"schedules by it\n", (unsigned long)priority);
	_gpuPriority = priority;
	return YES;
}

/* The offset is a place WITHIN a priority band (Apple's second argument is an unsigned
 * short, S24 in the encoding). With one ring there is no band to be placed in. */
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
	if (offset != 0) {
		RW_ONCE("a GPU priority offset of %u is ignored: this driver has "
			"one ring, so a place inside a priority band means nothing here\n",
			(unsigned)offset);
	}
	return [self setGPUPriority:priority];
}

/* The background priority is the one a queue gets while its process is not frontmost. Same
 * answer, kept separately so that the two reads do not lie about each other. */
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority
{
	RW_ONCE("a background GPU priority of %lu was asked for; remembered, "
		"not honoured, for the same reason as the foreground one\n",
		(unsigned long)priority);
	_backgroundGPUPriority = priority;
	return YES;
}

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
	(void)offset;
	return [self setBackgroundGPUPriority:priority];
}

- (NSUInteger)getGPUPriority           { return _gpuPriority; }
- (NSUInteger)getBackgroundGPUPriority { return _backgroundGPUPriority; }

/*
 * -setCompletionQueue: (v24@0:8@16) names the dispatch queue on which this command queue
 * delivers what finishes. -[IOGPUMetalCommandQueue setCompletionQueue:] (0x1ec178e88)
 * releases the queue it held, retains the new one into _MTLCommandQueue._completionQueue --
 * the ivar the base class already has a getter for -- and re-targets the queue's own
 * dispatch source at it (0x1ec1765e8), so that every command buffer's completion handler
 * runs there instead of on whichever thread the kernel's notification arrived on. That is
 * exactly why backboardd sets one: a completion handler that runs on a daemon's render
 * thread is a completion handler that can stall a frame.
 *
 * So this one is SERVED, not declined: the queue is kept, and -[DtvMetalCommandBuffer
 * commit] delivers the scheduled and completed handlers on it (see the note there -- before
 * this they ran inline, at the moment they were added, which is before the work they are
 * about). It is kept in Apple's ivar rather than in one of ours so that a queue built from
 * a descriptor that already carried a completion queue (there is a
 * -[MTLCommandQueueDescriptorInternal setCompletionQueue:]) reads back as what it is; the
 * retain is balanced by -[_MTLCommandQueue dealloc], the ivar's owner.
 */
- (void)setCompletionQueue:(dispatch_queue_t)queue
{
	Ivar ivar = dtv_completion_ivar();
	dispatch_queue_t held = ivar != NULL ?
	    (dispatch_queue_t)object_getIvar(self, ivar) : _completionQueue;

	if (held == queue) {
		return;
	}
	[queue retain];
	[held release];
	if (ivar != NULL) {
		object_setIvar(self, ivar, queue);
	} else {
		_completionQueue = queue;
	}
}

/* What this driver reads when it has something to deliver. Not an override of -completionQueue
 * (the base class's getter reads the same ivar): this is here for the Metal where that ivar
 * is not, so that one missing ivar does not quietly send every handler to the wrong thread. */
- (dispatch_queue_t)dtvCompletionQueue
{
	Ivar ivar = dtv_completion_ivar();

	return ivar != NULL ? (dispatch_queue_t)object_getIvar(self, ivar) : _completionQueue;
}

/* Append buffer to the enqueue-order list. Caller holds _orderLock. */
- (struct rw_cb_entry *)dtvAppendLocked:(DtvMetalCommandBuffer *)buffer
{
	struct rw_cb_entry *e = calloc(1, sizeof(*e));

	if (e == NULL) {
		return NULL;
	}
	e->buffer = buffer;
	e->prev = _orderTail;
	if (_orderTail != NULL) {
		_orderTail->next = e;
	} else {
		_orderHead = e;
	}
	_orderTail = e;
	buffer->_orderEntry = e;
	return e;
}

- (void)dtvEnqueue:(DtvMetalCommandBuffer *)buffer
{
	pthread_mutex_lock(&_orderLock);
	if (buffer->_orderEntry == NULL && !buffer->_orderDone) {
		if ([self dtvAppendLocked:buffer] != NULL) {
			[buffer dtvMarkEnqueued];
		}
	}
	pthread_mutex_unlock(&_orderLock);
}

/* Drain committed head entries to rw_submit_queue() WHILE HOLDING _orderLock so two committing
 * threads cannot swap two buffers. Returns YES when target itself was submitted. */
- (BOOL)dtvDrainAsyncLocked:(DtvMetalCommandBuffer *)target
{
	BOOL submitted = NO;

	while (_orderHead != NULL && _orderHead->committed) {
		struct rw_cb_entry *head = _orderHead;

		_orderHead = head->next;
		if (_orderHead != NULL) {
			_orderHead->prev = NULL;
		} else {
			_orderTail = NULL;
		}
		head->buffer->_orderEntry = NULL;
		if (head->buffer == target) {
			submitted = YES;
		}
		void (^run)(void) = head->work;

		free(head);
		dispatch_async(rw_submit_queue(), run);
		Block_release(run);
	}
	return submitted;
}

- (BOOL)dtvCommitAsync:(DtvMetalCommandBuffer *)buffer work:(void (^)(void))work
{
	pthread_mutex_lock(&_orderLock);
	buffer->_orderDone = YES;
	if (_orderHead == NULL) {
		dispatch_async(rw_submit_queue(), work);
		pthread_mutex_unlock(&_orderLock);
		return YES;
	}
	struct rw_cb_entry *e = buffer->_orderEntry;

	if (e == NULL) {
		e = [self dtvAppendLocked:buffer];
	}
	if (e == NULL) {
		dispatch_async(rw_submit_queue(), work);
		pthread_mutex_unlock(&_orderLock);
		return YES;
	}
	e->committed = YES;
	e->work = Block_copy(work);
	BOOL submitted = [self dtvDrainAsyncLocked:buffer];

	if (!submitted) {
		[buffer dtvMarkHeld];
	}
	pthread_mutex_unlock(&_orderLock);
	return submitted;
}

/* dtvmetal_async=0: run committed head entries in order outside _orderLock, one thread at a time.
 * Called with _orderLock held; returns with _orderLock unlocked. */
- (void)dtvDrainSyncLocked
{
	[self retain];
	_syncRunning = YES;
	_syncRunner = pthread_self();
	while (_orderHead != NULL && _orderHead->committed) {
		struct rw_cb_entry *head = _orderHead;

		_orderHead = head->next;
		if (_orderHead != NULL) {
			_orderHead->prev = NULL;
		} else {
			_orderTail = NULL;
		}
		head->buffer->_orderEntry = NULL;
		void (^run)(void) = head->work;

		free(head);
		pthread_mutex_unlock(&_orderLock);
		run();
		Block_release(run);
		pthread_mutex_lock(&_orderLock);
	}
	_syncRunning = NO;
	pthread_mutex_unlock(&_orderLock);
	[self release];
}

- (void)dtvCommitSync:(DtvMetalCommandBuffer *)buffer
{
	pthread_mutex_lock(&_orderLock);
	buffer->_orderDone = YES;
	if (_orderHead == NULL && !_syncRunning) {
		[self retain];
		_syncRunning = YES;
		_syncRunner = pthread_self();
		pthread_mutex_unlock(&_orderLock);
		[buffer dtvRunWork];
		pthread_mutex_lock(&_orderLock);
		while (_orderHead != NULL && _orderHead->committed) {
			struct rw_cb_entry *head = _orderHead;

			_orderHead = head->next;
			if (_orderHead != NULL) {
				_orderHead->prev = NULL;
			} else {
				_orderTail = NULL;
			}
			head->buffer->_orderEntry = NULL;
			void (^run)(void) = head->work;

			free(head);
			pthread_mutex_unlock(&_orderLock);
			run();
			Block_release(run);
			pthread_mutex_lock(&_orderLock);
		}
		_syncRunning = NO;
		pthread_mutex_unlock(&_orderLock);
		[self release];
		return;
	}
	struct rw_cb_entry *e = buffer->_orderEntry;

	if (e == NULL) {
		e = [self dtvAppendLocked:buffer];
	}
	if (e == NULL) {
		pthread_mutex_unlock(&_orderLock);
		[buffer dtvRunWork];
		return;
	}
	e->committed = YES;
	BOOL held = NO;

	for (struct rw_cb_entry *p = _orderHead; p != NULL && p != e; p = p->next) {
		if (!p->committed) {
			held = YES;
			break;
		}
	}
	if (held) {
		[buffer dtvMarkHeld];
	}
	if (held || _syncRunning) {
		[buffer dtvEnsureRan];
	}
	e->work = Block_copy(^{ [buffer dtvRunWork]; });
	if (_syncRunning) {
		BOOL same = pthread_equal(pthread_self(), _syncRunner) != 0;

		pthread_mutex_unlock(&_orderLock);
		if (!held && !same) {
			[buffer dtvWaitRan:"commit"];
		}
		return;
	}
	if (_orderHead != NULL && _orderHead->committed) {
		[self dtvDrainSyncLocked];
	} else {
		pthread_mutex_unlock(&_orderLock);
	}
}

/* Called from -[DtvMetalCommandBuffer dealloc] when a buffer was enqueued and never committed:
 * unlink it and let anything committed behind it run. */
- (void)dtvDropEnqueued:(DtvMetalCommandBuffer *)buffer
{
	pthread_mutex_lock(&_orderLock);
	struct rw_cb_entry *e = buffer->_orderEntry;

	if (e != NULL) {
		if (e->prev != NULL) {
			e->prev->next = e->next;
		} else {
			_orderHead = e->next;
		}
		if (e->next != NULL) {
			e->next->prev = e->prev;
		} else {
			_orderTail = e->prev;
		}
		buffer->_orderEntry = NULL;
		free(e);
	}
	if (rw_async_mode() != 0) {
		(void)[self dtvDrainAsyncLocked:nil];
		pthread_mutex_unlock(&_orderLock);
	} else if (!_syncRunning && _orderHead != NULL && _orderHead->committed) {
		[self dtvDrainSyncLocked];
	} else {
		pthread_mutex_unlock(&_orderLock);
	}
}

- (void)dealloc
{
	/* Only the copy this driver keeps itself: the one in Apple's ivar belongs to
	 * -[_MTLCommandQueue dealloc], and releasing it twice would be worse than leaking
	 * one dispatch queue in the Metal where that dealloc does not. */
	[_completionQueue release];
	if (_flights != NULL) {
		dispatch_release(_flights);
	}
	while (_orderHead != NULL) {
		struct rw_cb_entry *next = _orderHead->next;

		if (_orderHead->work != NULL) {
			Block_release(_orderHead->work);
		}
		free(_orderHead);
		_orderHead = next;
	}
	pthread_mutex_destroy(&_orderLock);
	[super dealloc];
}

@end

/*
 * MTLCommandBufferStatus, AND WHAT A LOG FROM BEFORE THIS CHANGE SAYS.
 *
 * These are Metal's own numbers (MTLCommandBuffer.h): NotEnqueued 0, Enqueued 1, Committed 2,
 * Scheduled 3, Completed 4, Error 5. -[MTLCommandBuffer status] is how real code decides that a
 * buffer is done, so they are not cosmetic.
 *
 * Until 2026-10-21 this file answered 3 for committed, 4 for scheduled and 6 for completed -- and
 * 6 is not a status at all. Under those numbers an application comparing with
 * MTLCommandBufferStatusCompleted (4) saw completion the moment -commit returned, BEFORE the GPU
 * fence of -waitUntilCompleted was paid, and after the fence it saw a number Metal does not
 * define. Error was 5 by coincidence and has not moved.
 *
 * Every boot log under logs/ was written by the old numbering and none of them is going to be
 * regenerated, so those numbers have to be DATED rather than reinterpreted. That is what the
 * banner in -initWithDtvQueue: below is for: it names the numbering of the log that carries
 * it, and it is printed out of these constants, so the line cannot drift from what -status
 * answers. A log without that line is older than this change, and in it "status 6" is this
 * completion, "status 4" is a buffer that was only submitted, and 2 and 3 do not occur at all.
 * That is the rule tools/air/metalcheck.py reads a log by, and the measurement that makes it
 * safe: over all 141 logs in logs/ the only statuses the test ever printed are 5 (128 times) and
 * 6 (990 times) -- never 4.
 *
 * One file more keys on the old numbers and is NOT part of this change: ../../userland/userland/src/
 * metal_drv_test.m compares [cmd status] with the literal 6 in five places (its lines 1200, 1526,
 * 2041, 2293, 2795) and prints the literal "status 6" in a sixth (2308). Until those move, a boot
 * with this driver has the test calling every completed buffer a failure: the sweep prints
 * "drvtest: drawall <name> status 4" with nothing after it and reads back no pixel, and the single
 * draw returns before its own readback. metalcheck.py names that shape when it sees it.
 */
enum {
	RW_CB_NOT_ENQUEUED = 0,
	RW_CB_ENQUEUED     = 1,
	RW_CB_COMMITTED    = 2,
	RW_CB_SCHEDULED    = 3,
	RW_CB_COMPLETED    = 4,
	RW_CB_ERROR        = 5,
};

/*
 * WHERE A COMMAND BUFFER'S WORK RUNS: boot-arg dtvmetal_async=N (Q183).
 *
 * 0, the default: in -commit itself, on the committing thread, as this driver always did. Metal's own
 * -commit returns at once and the GPU works on; here the processor IS the GPU, and a frame of softpipe
 * under QEMU is 1 to 160 s -- all of it inside -commit. m27-mu-46 (four vCPUs) measured what that holds:
 * the window server's CoreAnimation thread that commits (`WindowServer[102:33d]`, whose `Timer delayed
 * by N s` repeats every slow buffer's time to the second), SkyLight's main thread (1e2, silent during
 * each commit, back the second it ends) and through them the clients: SecurityAgent's login steps came
 * one per frame, each right after a commit ended, and a login that took 8 min on one core was still
 * going after 22. The commit never waited for rw_pipe_lock (`after waiting 0 ms for the context`): the
 * lock is not what starves, the synchronous commit is.
 *
 * 1: -commit hands the buffer to ONE serial submission thread (rw_submit_queue) and returns; that thread
 *    runs the buffers in commit order, each under rw_pipe_lock exactly as -commit did, so the Gallium
 *    context stays single-threaded and nothing else about a buffer's work changes. -waitUntilCompleted
 *    waits for the run first; handlers go to the queue's completion queue, or to rw_handler_queue (never
 *    the submission thread, so a handler that waits on a later buffer cannot deadlock it). The queue's
 *    slot (maxCommandBufferCount) comes back when the work has run, which bounds what is in flight.
 *    -waitUntilScheduled returns at once, as before.
 * 2: as 1, and -waitUntilScheduled and -commitAndWaitUntilSubmitted, WindowServer's way, also wait for
 *    the run. The display copies a surface when it is
 *    swapped (DtvMobileFramebuffer's present), not when the GPU is done with it: if CoreAnimation waits
 *    for its buffer to be scheduled before it swaps, as a driver whose GPU and display order their work
 *    themselves would let it, this keeps every present after its frame. Mode 1 does not, and may show a
 *    surface's previous frame; the "first -waitUntilScheduled" line below says whether 2 is needed.
 *    And -commit itself waits for a buffer that writes a surface back when nobody asks when that is
 *    (rw_commit_waits).
 * 3: as 2, without that wait in -commit.
 */
static int rw_dtrace_level(void);
static unsigned rw_ctrace_max(void);

static int
rw_async_mode(void)
{
	static int mode;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		mode = 0;
		if (dtv_boot_args(args, &size) == 0 &&
		    (at = strstr(args, "dtvmetal_async=")) != NULL) {
			mode = at[15] >= '1' && at[15] <= '3' ? at[15] - '0' : 0;
		}
		if (mode != 0) {
			rw_print("dtvmetal_async=%d: command buffers run on one submission thread, in commit order, "
			         "under the context's lock; -commit returns at once%s\n", mode,
			         mode >= 2 ? ", -waitUntilScheduled waits for the run" : "");
		}
	});
	return mode;
}

/*
 * dtvmetal_async=2: whether -commit waits for the run of a buffer that writes surfaces back.
 *
 * With Apple's drivers a program may give CoreAnimation a surface right after the -commit of the
 * buffer that draws it: the GPU's kernel driver keeps WindowServer's own work behind it. Nothing does
 * here: WindowServer took the surface in before it was written, and nobody told it to look again, so
 * the last tile of a picture in Preview appeared with the next change on the screen, up to a minute
 * later (m27-hw-116, 2026-12-22). A program that calls -waitUntilScheduled, as WebKit's GPU process
 * does, orders that itself; so does a buffer with a scheduled handler, which is how a drawable is
 * presented. WindowServer waits with -commitAndWaitUntilSubmitted before it swaps; its scheduled
 * handlers only count.
 */
static BOOL rw_waits_scheduled;

static BOOL
rw_compositor(void)
{
	static BOOL compositor;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		compositor = strcmp(getprogname(), "WindowServer") == 0;
	});
	return compositor;
}

static BOOL
rw_commit_waits(void)
{
	return rw_async_mode() == 2 && !rw_compositor() &&
	    !__atomic_load_n(&rw_waits_scheduled, __ATOMIC_RELAXED);
}

/*
 * dtvmetal_early=1: A FRAME OF THE SCREEN IS SWAPPED WHILE THE GPU DRAWS IT. WindowServer ends a frame with
 * -commitAndWaitUntilSubmitted, swaps, and begins the next one; that call lasted until the GPU had drawn, so the
 * processor and the GPU worked in turns, 30 ms a frame, 10 of them the GPU's (m27-hw-200). Submitted is what the call
 * asks for. It is enough here too when what comes after orders itself: with dtvfbring the framebuffer's thread waits for
 * the jobs that name the surface before it copies it, and ends no swap whose surface could then be drawn again too soon
 * (dtv_fbring.h). Nobody else waits so: a surface that a program reads, a capture say, is still written when the call
 * returns. The framebuffer lists the last surfaces it was given, and only those may leave early.
 */
static BOOL
rw_early_mode(void)
{
	static BOOL on;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		on = rw_compositor() && dtv_boot_args(args, &size) == 0 &&
		    (at = strstr(args, "dtvmetal_early=")) != NULL && (at == args || at[-1] == ' ') && at[15] == '1';
		if (on) {
			rw_print("dtvmetal_early=1: a frame of the screen is swapped once it is submitted\n");
		}
	});
	return on;
}

/* Whether the display was given this surface lately (DtvShownSurfaces: 32-bit identifiers). */
static BOOL
rw_display_shows(uint32_t surface)
{
	static io_service_t display;
	static dispatch_once_t once;
	BOOL shown = NO;

	dispatch_once(&once, ^{
		display = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("DtvMobileFramebuffer"));
	});
	CFTypeRef list = display == IO_OBJECT_NULL ? NULL :
	    IORegistryEntryCreateCFProperty(display, CFSTR("DtvShownSurfaces"), kCFAllocatorDefault, 0);
	if (list != NULL) {
		if (CFGetTypeID(list) == CFDataGetTypeID()) {
			const uint8_t *bytes = CFDataGetBytePtr((CFDataRef)list);

			for (CFIndex at = 0; at + 4 <= CFDataGetLength((CFDataRef)list); at += 4) {
				uint32_t one;

				memcpy(&one, bytes + at, sizeof(one));
				shown = shown || (one == surface && one != 0);
			}
		}
		CFRelease(list);
	}
	return shown;
}

static dispatch_queue_t
rw_submit_queue(void)
{
	static dispatch_queue_t queue;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		/* the committer's class: the window server commits from a user-interactive thread; and an
		 * autorelease pool per buffer, as the committer's own run loop gave the synchronous -commit */
		queue = dispatch_queue_create("com.darwintv.dtvmetal.submit",
		    dispatch_queue_attr_make_with_qos_class(
			dispatch_queue_attr_make_with_autorelease_frequency(DISPATCH_QUEUE_SERIAL,
			    DISPATCH_AUTORELEASE_FREQUENCY_WORK_ITEM), QOS_CLASS_USER_INTERACTIVE, 0));
	});
	return queue;
}

/*
 * WHERE A COMMAND BUFFER ENDS: boot-arg dtvmetal_fence=1, with dtvmetal_async and the kernel's queue of GPU jobs
 * (dtvgpu_queue=1). Off, the run waits for the GPU at its end. On, it submits the work and leaves a fence to a
 * second thread, rw_waiter_queue, and the next command buffer is encoded while the GPU draws this one. That thread
 * waits for the fence without the context's lock, and then does the rest in the order of the commits: the write-backs
 * to the surfaces, their seeds, the status, the queue's slot, the events and the handlers. A buffer is said to be
 * scheduled only then too: another process may read its surfaces from that moment.
 *
 * One thread for all the queues, and not one a queue: they share the one context, whose jobs the GPU runs in order,
 * and a buffer may count on one of another queue that was committed before (gldrawable.m does).
 */
static BOOL
rw_fence_mode(DtvMetalDevice *device)
{
	static BOOL on;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at, *why = NULL;

		if (dtv_boot_args(args, &size) != 0 ||
		    (at = strstr(args, "dtvmetal_fence=")) == NULL || (at != args && at[-1] != ' ') || at[15] != '1') {
			return;
		}
		if (rw_async_mode() == 0) {
			why = "it needs dtvmetal_async";
		} else if (mesa.queued == NULL || mesa.flush_fence == NULL || mesa.fence_wait == NULL ||
		           mesa.fence_destroy == NULL || mesa.buffer_wait == NULL || mesa.reading_create == NULL ||
		           mesa.reading_read == NULL || mesa.reading_destroy == NULL) {
			why = "the compiler library is older";
		} else if ([device mesaDevice] == NULL || !mesa.queued([device mesaDevice])) {
			why = "the kernel has no queue of GPU jobs (dtvgpu_queue=1)";
		} else if (rw_dtrace_level() != 0 || rw_ctrace_max() != 0 || strstr(args, "dtvmetal_sync=1") != NULL) {
			why = "a trace reads what each command buffer drew";
		}
		on = why == NULL;
		rw_print("dtvmetal_fence=1: %s%s\n", on ? "the next command buffer is encoded while the GPU draws"
		                                          : "off, ", on ? "" : why);
	});
	return on;
}

static dispatch_queue_t
rw_waiter_queue(void)
{
	static dispatch_queue_t queue;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		queue = dispatch_queue_create("com.darwintv.dtvmetal.waiter",
		    dispatch_queue_attr_make_with_qos_class(
			dispatch_queue_attr_make_with_autorelease_frequency(DISPATCH_QUEUE_SERIAL,
			    DISPATCH_AUTORELEASE_FREQUENCY_WORK_ITEM), QOS_CLASS_USER_INTERACTIVE, 0));
	});
	return queue;
}

static dispatch_queue_t
rw_handler_queue(void)
{
	static dispatch_queue_t queue;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		queue = dispatch_queue_create("com.darwintv.dtvmetal.handlers",
		    dispatch_queue_attr_make_with_qos_class(
			dispatch_queue_attr_make_with_autorelease_frequency(DISPATCH_QUEUE_SERIAL,
			    DISPATCH_AUTORELEASE_FREQUENCY_WORK_ITEM), QOS_CLASS_USER_INTERACTIVE, 0));
	});
	return queue;
}

/* A draw that failed for want of a buffer: which stage has which, for the first few. */
static void
rw_say_unbound(DtvMetalWork *work, const char *why)
{
	static unsigned said;
	char line[512];
	size_t at = 0;

	if (strstr(why, "reads buffer") == NULL || said >= 4) {
		return;
	}
	said++;
	line[0] = '\0';
	for (unsigned stage = 0; stage < 2; stage++) {
		unsigned n = stage == 0 ? work->vertexBufferCount : work->count;

		for (unsigned i = 0; i < n && at < sizeof(line); i++) {
			id b = stage == 0 ? work->vertexBuffers[i] : work->buffers[i];

			at += (size_t)snprintf(line + at, sizeof(line) - at, " %c%u=%lu", stage == 0 ? 'v' : 'f',
			    i, b != nil ? (unsigned long)[(id<MTLBuffer>)b length] : 0ul);
		}
	}
	rw_print("a draw of %u (primitive %u) wants a buffer; bound, by length:%s\n", work->vertexCount,
	         work->primitive, line);
}

@implementation DtvMetalCommandBuffer {
	DtvMetalCommandQueue *_queue;
	NSMutableArray *_work;
	NSError *_error;
	_Atomic NSUInteger _status;     /* (dtvmetal_fence: written by one thread, read by others) */
	BOOL _commitStarted;            /* atomic: guards against a second -commit */
	BOOL _held;                     /* atomic: committed behind an uncommitted enqueued buffer */
	BOOL _fenced;                   /* dtvmetal_fence: it ends on the waiter's thread */
	BOOL _owesSlot;                 /* this buffer holds one of the queue's slots */
	pthread_mutex_t _handlerLock;   /* guards _scheduled, _completed, _signals and Swift awaits */
	NSMutableArray *_scheduled, *_completed;   /* handler blocks, copied to the heap */
	NSMutableArray *_awaitScheduled, *_awaitCompleted; /* Swift await blocks, copied to the heap */
	BOOL _awaitOver[2];             /* 0: scheduled handlers done; 1: completed handlers done */
	NSMutableArray *_signals;       /* { event, value } pairs, set once the work is done */
	NSUInteger _protectionOptions;  /* what the window server asked for; see -setProtectionOptions: */
	/* dtvmetal_async (above): left once the work has run; when -commit handed it over, and by whom;
	 * the surfaces behind every texture the recorded work names, in use (IOSurfaceIncrementUseCount)
	 * from the recording of the work to the buffer's completion (-dtvSurfacesDone) */
	dispatch_group_t _ran;
	dispatch_group_t _left;   /* dtvmetal_early: as _ran, or sooner (-dtvLeave) */
	BOOL _hasLeft;
	uint64_t _committedAt;
	uint64_t _committer;
	NSMutableArray *_inUse;
	uint64_t _number;         /* dtvmetal_ycbcr: -dtvNumber, 0 until it is asked */
}

+ (void)load
{
	/* _MTLCommandBuffer declares no protocol: the conformance lives on each driver's own
	 * command buffer class. MetalPerformanceShaders asks for it before it caches anything
	 * on a command buffer: -[MPSCommandBufferImageCache initWithCommandBuffer:]
	 * (0x18a72e044) answers nil when conformsToProtocol:@protocol(MTLCommandBuffer) says
	 * NO, and MPSAutoCache::MPSAutoCache (0x18a72ed64) then reads +0x18 of that nil.
	 * That is how the window server died at far 0x18 once the Dock was alive and SkyLight's
	 * desktop_window_effects_update ran an MPSImage kernel (m5-v25x). Only the conformance is
	 * tested there, and this class implements MTLCommandBuffer's members through
	 * _MTLCommandBuffer and its own methods, so the declaration is honest. */
	Protocol *p = objc_getProtocol("MTLCommandBuffer");

	if (p != NULL && !class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
		rw_print("class_addProtocol(MTLCommandBuffer) refused\n");
	}
}

/*
 * Darwin 26: CA::OGL::MetalContext::start_command_buffer names the tasks a command buffer's
 * GPU time is to be billed to (memory and energy accounting, Apple's GPU driver). There is
 * no accounting here; every command buffer of the window server gets this.
 */
- (void)setResponsibleTaskIDs:(const unsigned int *)ids count:(NSUInteger)count
{
	(void)ids;
	(void)count;
}

/*
 * The window server sends this to every command buffer it makes, and until it was answered the
 * boot of 22 October 01:51 ended it 78 times with
 *
 *   NSInvalidArgumentException: -[DtvMetalCommandBuffer setProtectionOptions:]:
 *   unrecognized selector sent to instance
 *
 * -- an uncaught Objective-C exception out of CA::WindowServer::IOMFBServer::thread_body, which
 * is terminate() and not a refusal we could read.
 *
 * It was missed by owes.py for a reason worth keeping: that tool counts what the PROTOCOLS
 * require, and this pair is declared on a CLASS -- IOGPUMetalCommandBuffer, whose own
 * _protectionOptions ivar it is. Our command buffer descends from _MTLCommandBuffer and not
 * from IOGPU's, so nothing in the chain answers it and nothing in the protocol lists says it is
 * missing. Every selector Apple's own counterpart class declares is a selector a caller may
 * send, and the protocols are only part of that list.
 *
 * The value is kept and not honoured. Protected content means memory the GPU can read and the
 * processor cannot, which this port has nothing to provide: a buffer of ours is ordinary memory
 * on both sides. So a non-zero request says so once rather than being refused -- the window
 * server asks for it on buffers that carry no protected content at all, and refusing would stop
 * a composite that is in no danger.
 */
- (void)setProtectionOptions:(NSUInteger)options
{
	if (options != 0 && _protectionOptions != options) {
		RW_ONCE("a command buffer was asked for protection options %lu, and this "
			"driver has no protected memory to give: the request is kept and not honoured, "
			"because nothing it would protect is protected here either\n",
			(unsigned long)options);
	}
	_protectionOptions = options;
}

- (NSUInteger)protectionOptions
{
	return _protectionOptions;
}

- (instancetype)initWithDtvQueue:(DtvMetalCommandQueue *)queue
{
	/* what IOGPUMetalCommandBuffer sends to super, retained references and no debug mode.
	 * THIS CALL BLOCKS when the queue's semaphore is empty -- see the long note above
	 * DtvMetalCommandQueue -- so by the time it returns, a slot is held and owed. */
	self = [super initWithQueue:queue retainedReferences:YES synchronousDebugMode:NO];
	if (self == nil) {
		return nil;
	}
	_queue = [queue retain];
	_work = [[NSMutableArray alloc] init];
	/* The numbering this log is written in, said once per process and printed out of the
	 * constants that answer -status: a log that does NOT carry this line was written before
	 * the numbers became Metal's, and says committed 3, scheduled 4, completed 6 (see the
	 * note above this class). */
	RW_ONCE("MTLCommandBufferStatus: committed %u, scheduled %u, completed %u, "
		"error %u -- Metal's own numbers; a log without this line was written by the old "
		"ones (committed 3, scheduled 4, completed 6)\n",
		(unsigned)RW_CB_COMMITTED, (unsigned)RW_CB_SCHEDULED,
		(unsigned)RW_CB_COMPLETED, (unsigned)RW_CB_ERROR);
	_status = RW_CB_NOT_ENQUEUED;
	pthread_mutex_init(&_handlerLock, NULL);
	_owesSlot = YES;
	[queue dtvTookSlot];
	return self;
}

/*
 * Give the queue's slot back, exactly once. Called at the end of -commit, where this
 * driver's work is already done, and at -dealloc for a buffer that was never committed --
 * which is the case Apple's _needsCommandBufferSemaphoreSignal exists for and the one that
 * would otherwise lose a slot for the life of the process.
 */
- (void)dtvReturnSlot
{
	dispatch_semaphore_t semaphore;

	if (!_owesSlot) {
		return;
	}
	_owesSlot = NO;
	dtv_clear_semaphore_debt(self);
	[_queue dtvReturnedSlot];
	semaphore = dtv_queue_semaphore(_queue);
	if (semaphore != nil) {
		dispatch_semaphore_signal(semaphore);
	}
}

- (void)dealloc
{
	[self dtvReturnSlot];
	if (_orderEntry != NULL) {
		[_queue dtvDropEnqueued:self];
	}
	[_work release];
	[_error release];
	[_scheduled release];
	[_completed release];
	[_awaitScheduled release];
	[_awaitCompleted release];
	[_signals release];
	[_queue release];
	pthread_mutex_destroy(&_handlerLock);
	if (_left != nil) {
		dispatch_release(_left);
	}
	if (_ran != nil) {
		dispatch_release(_ran);
	}
	[self dtvSurfacesDone];
	[super dealloc];
}

- (id)device       { return [_queue device]; }
- (id)commandQueue { return _queue; }
- (NSUInteger)status { return _status; }
- (NSError *)error { return _status == RW_CB_ERROR ? _error : nil; }   /* (written before the status) */
- (BOOL)retainedReferences { return YES; }

- (id)computeCommandEncoder
{
	return [[[DtvMetalComputeEncoder alloc] initWithDtvCommandBuffer:self]
		   autorelease];
}

- (id)renderCommandEncoderWithDescriptor:(id)descriptor
{
	if (descriptor == nil) {
		rw_print("a render pass needs a descriptor\n");
		return nil;
	}
	return [[[DtvMetalRenderEncoder alloc] initWithDtvCommandBuffer:self
								    descriptor:descriptor]
		   autorelease];
}

- (id)parallelRenderCommandEncoderWithDescriptor:(id)descriptor
{
	(void)descriptor;
	return nil;   /* one encoder at a time here; a parallel pass needs the split */
}

/* The rest of what MTLCommandBuffer requires of a driver. Each declines rather than being
 * absent, for the reason the device's own 44 were answered: a missing selector aborts the
 * caller, and these are the four that were still missing. */
- (id)blitCommandEncoder
{
	return [[[DtvMetalBlitEncoder alloc] initWithDtvCommandBuffer:self] autorelease];
}
- (id)blitCommandEncoderWithDescriptor:(id)descriptor
{
	(void)descriptor;               /* (its sample buffer attachments: counters, not kept here) */
	return [self blitCommandEncoder];
}
- (id)resourceStateCommandEncoder { return nil; }
- (id)accelerationStructureCommandEncoder { return nil; }
/*
 * An event the GPU sets when it reaches this point. The window server's renderer signals a
 * shared event at the end of every frame and swaps the frame to the display only once that
 * value is reached; ignored, the frames were drawn (384 submissions in five seconds) and none
 * was ever shown. There is one ring here and the work of a command buffer is done in order,
 * so "reached this point" is "this command buffer is done": the values are set then.
 */
- (void)encodeSignalEvent:(id)event value:(uint64_t)value
{
	if (event == nil) {
		return;
	}
	RW_ONCE("a command buffer signals an event (a %s): its value is set when the buffer is done\n",
		class_getName(object_getClass(event)));
	if (_signals == nil) {
		_signals = [[NSMutableArray alloc] init];
	}
	[_signals addObject:@[ event, @(value) ]];
}

/* waiting is ordering, and a single in-order ring is ordered already */
- (void)encodeWaitForEvent:(id)event value:(uint64_t)value { (void)event; (void)value; }

- (id)computeCommandEncoderWithDispatchType:(NSUInteger)type
{
	(void)type;   /* serial and concurrent dispatch are the same here: one queue, in order */
	return [self computeCommandEncoder];
}

- (void)recordWork:(DtvMetalWork *)work
{
	if (work->blit != 0 && (rw_ycbcr_texture(work->blitFrom) != nil || rw_ycbcr_texture(work->blitTo) != nil)) {
		RW_ONCE("a copy from or into a render target of two planes is left out: it has no one format\n");
		return;
	}
	[work retainResources];
	[_work addObject:work];
	[self dtvHoldSurfacesOf:work];
}

/* What a target of two planes asks of the buffer that draws into it (DtvYCbCrBuffer). */
- (uint64_t)dtvNumber
{
	static _Atomic uint64_t last;

	if (_number == 0) {
		_number = atomic_fetch_add(&last, 1) + 1;
	}
	return _number;
}

- (NSUInteger)dtvWorkCount { return [_work count]; }

- (void)dtvMoveWorkFrom:(NSUInteger)from before:(NSUInteger)to
{
	NSUInteger count = [_work count];

	if (to >= from || from >= count) {
		return;
	}
	NSArray *moved = [_work subarrayWithRange:NSMakeRange(from, count - from)];

	[_work removeObjectsInRange:NSMakeRange(from, count - from)];
	[_work insertObjects:moved atIndexes:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(to, count - from)]];
}

- (BOOL)dtvWritesSurface:(IOSurfaceRef)surface since:(NSUInteger)since
{
	for (NSUInteger i = since; i < [_work count]; i++) {
		id targets[RW_MAX_BUFFERS] = { nil };
		unsigned count = [(DtvMetalWork *)[_work objectAtIndex:i] dtvWrittenTextures:targets];

		for (unsigned k = 0; k < count; k++) {
			if ([targets[k] isKindOfClass:[DtvMetalTexture class]] &&
			    [[(DtvMetalTexture *)targets[k] dtvWriteBackTexture] dtvWrittenSurface] == surface) {
				return YES;
			}
		}
	}
	return NO;
}

- (id)dtvOwnPass:(MTLRenderPassDescriptor *)descriptor
{
	return [self renderCommandEncoderWithDescriptor:descriptor];
}

- (void)dtvMarkEnqueued
{
	_status = RW_CB_ENQUEUED;
}

- (void)dtvMarkHeld
{
	__atomic_store_n(&_held, YES, __ATOMIC_RELEASE);
}

- (void)dtvEnsureRan
{
	if (_ran == nil) {
		_ran = dispatch_group_create();
		dispatch_group_enter(_ran);
		(void)__atomic_add_fetch(&rw_runs_in_flight, 1, __ATOMIC_RELAXED);
	}
}

- (void)enqueue
{
	[_queue dtvEnqueue:self];
}

/* One blit (DtvMetalBlitEncoder), at the commit, in its place among the draws and dispatches. */
enum { RW_BLIT_TEXTURE = 1, RW_BLIT_BUFFER, RW_BLIT_FILL, RW_BLIT_TO_TEXTURE, RW_BLIT_TO_BUFFER, RW_BLIT_MIPMAPS };

static BOOL
rw_run_blit(DtvMetalWork *w, char *why, size_t size)
{
	static unsigned said[8];

	/* the first few of each kind, with what they move: which of them the window server uses, and on what */
	if (w->blit < 8 && said[w->blit]++ < 6) {
		id from = w->blitFrom, to = w->blitTo;
		BOOL ft = [from respondsToSelector:@selector(pixelFormat)], tt = [to respondsToSelector:@selector(pixelFormat)];

		rw_print("blit %u: from %s %lux%lu format %lu (level %u slice %u at %u,%u, %ux%u) to %s %lux%lu format %lu "
		         "(level %u slice %u at %u,%u); %zu bytes, offsets %zu %zu, row %zu\n", w->blit,
		         ft ? "texture" : from ? "buffer" : "-", ft ? (unsigned long)[from width] : 0ul,
		         ft ? (unsigned long)[from height] : 0ul, ft ? (unsigned long)[from pixelFormat] : 0ul, w->fromLevel,
		         w->fromSlice, w->fromOrigin[0], w->fromOrigin[1], w->blitSize[0], w->blitSize[1],
		         tt ? "texture" : to ? "buffer" : "-", tt ? (unsigned long)[to width] : 0ul,
		         tt ? (unsigned long)[to height] : 0ul, tt ? (unsigned long)[to pixelFormat] : 0ul, w->toLevel, w->toSlice,
		         w->toOrigin[0], w->toOrigin[1], w->blitBytes, w->fromOffset, w->toOffset, w->bytesPerRow);
	}
	switch (w->blit) {
	case RW_BLIT_TEXTURE:
		return mesa.texture_copy != NULL &&
		       MESA(texture_copy, [w->blitFrom mesaTexture], w->fromSlice, w->fromLevel, w->fromOrigin, w->blitSize,
					 [w->blitTo mesaTexture], w->toSlice, w->toLevel, w->toOrigin, why, size) == 0;
	case RW_BLIT_BUFFER:
		return mesa.buffer_copy != NULL &&
		       MESA(buffer_copy, [w->blitFrom mesaBuffer], w->fromOffset, [w->blitTo mesaBuffer], w->toOffset,
					w->blitBytes, why, size) == 0;
	case RW_BLIT_FILL:
		return mesa.buffer_fill != NULL &&
		       MESA(buffer_fill, [w->blitTo mesaBuffer], w->toOffset, w->blitBytes, w->fillValue, why, size) == 0;
	case RW_BLIT_TO_TEXTURE:
		return mesa.buffer_texture_copy != NULL &&
		       MESA(buffer_texture_copy, [w->blitFrom mesaBuffer], w->fromOffset, w->bytesPerRow, w->bytesPerImage,
						[w->blitTo mesaTexture], w->toSlice, w->toLevel, w->toOrigin, w->blitSize, 1,
						w->blitOptions, why, size) == 0;
	case RW_BLIT_TO_BUFFER:
		return mesa.buffer_texture_copy != NULL &&
		       MESA(buffer_texture_copy, [w->blitTo mesaBuffer], w->toOffset, w->bytesPerRow, w->bytesPerImage,
						[w->blitFrom mesaTexture], w->fromSlice, w->fromLevel, w->fromOrigin,
						w->blitSize, 0, w->blitOptions, why, size) == 0;
	case RW_BLIT_MIPMAPS:
		return mesa.generate_mipmaps != NULL && MESA(generate_mipmaps, [w->blitTo mesaTexture], why, size) == 0;
	}
	snprintf(why, size, "a blit of an unknown kind");
	return NO;
}

/* -dtvTakeCallerBytes' one object: a buffer, or a texture over one; anything else has no caller's pages */
static void
rw_take_caller_bytes(id object, unsigned commit)
{
	if ([object isKindOfClass:[DtvMetalTexture class]]) {
		object = [[(DtvMetalTexture *)object dtvRoot] dtvCopiedBuffer];
	}
	if ([object isKindOfClass:[DtvMetalBuffer class]]) {
		[(DtvMetalBuffer *)object dtvTakeCallerBytesForCommit:commit];
	}
}

/* Metal's own rule, kept: the recorded dispatches run at the commit and not when they were encoded --
 * in -commit itself by default, on the submission thread with dtvmetal_async (rw_async_mode), and
 * always in the order in which buffers of one queue were enqueued. */
- (void)commit
{
	BOOL expected = NO;

	if (!__atomic_compare_exchange_n(&_commitStarted, &expected, YES, false, __ATOMIC_ACQ_REL,
					 __ATOMIC_RELAXED)) {
		RW_ONCE("a command buffer was committed twice; the second -commit is ignored\n");
		return;
	}
	if (rw_async_mode() == 0) {
		[self dtvTakeCallerBytes];
		_status = RW_CB_COMMITTED;
		[_queue dtvCommitSync:self];
		return;
	}
	_ran = dispatch_group_create();
	dispatch_group_enter(_ran);
	if (rw_early_mode()) {
		_left = dispatch_group_create();
		dispatch_group_enter(_left);
	}
	(void)__atomic_add_fetch(&rw_runs_in_flight, 1, __ATOMIC_RELAXED);
	[self dtvTakeCallerBytes];
	/* (the surfaces are already in use from -recordWork:) */
	_committedAt = mach_absolute_time();
	(void)pthread_threadid_np(NULL, &_committer);
	_status = RW_CB_COMMITTED;
	{
		char who[96];

		RW_ONCE("dtvmetal_async: the first command buffer is committed by %s\n", rw_thread_say(who, sizeof(who)));
	}
	/* (asked before the run, which empties both lists) */
	pthread_mutex_lock(&_handlerLock);
	BOOL noScheduled = [_scheduled count] == 0;
	pthread_mutex_unlock(&_handlerLock);
	BOOL wait = [self dtvWritesSurface] && noScheduled && rw_commit_waits();

	/* the block retains this buffer until its work has run and its handlers are handed over */
	void (^work)(void) = ^{
		static BOOL named;

		if (!named) {
			named = YES;
			(void)pthread_setname_np("dtvmetal.submit");
		}
		rw_on_submission_thread = YES;
		[self dtvRunWork];
		rw_on_submission_thread = NO;
	};
	BOOL submitted = [_queue dtvCommitAsync:self work:work];
	/* skip rw_commit_waits when held behind an uncommitted buffer: the same thread may commit
	 * that earlier buffer next */
	if (wait && submitted) {
		RW_ONCE("dtvmetal_async=2: -commit waits for a buffer that writes a surface and has no "
		        "scheduled handler\n");
		[self dtvWaitRan:"commit"];
	}
}

/* dtvmetal_async: the run is over (the context left, the surfaces written back); wake the waiters
 * before the slot and the handlers, so a handler's own -waitUntilCompleted does not wait for itself. */
- (void)dtvRan
{
	[self dtvLeave];
	if (_ran != nil) {
		(void)__atomic_sub_fetch(&rw_runs_in_flight, 1, __ATOMIC_RELEASE);
		dispatch_group_leave(_ran);
	}
}

/* dtvmetal_early: whoever sent -commitAndWaitUntilSubmitted goes on. On the submission thread, before the run is handed
 * to the waiter's, or at the end of the run: once. */
- (void)dtvLeave
{
	if (_left != nil && !_hasLeft) {
		_hasLeft = YES;
		dispatch_group_leave(_left);
	}
}

/*
 * dtvmetal_fence, before the run and without the context's lock (the write-backs may need it): the texture objects
 * this buffer uses whose surface, or buffer, another command buffer has still to write back (rw_back_wait). Sampling
 * the very object that was drawn into waits for nothing: the GPU's order is enough. What this buffer writes back
 * itself is added to the table by the same thread, at the end of the run, so none is missed.
 */
- (void)dtvWaitForWriteBacks
{
	pthread_mutex_lock(&rw_back_lock);
	BOOL none = rw_back_count == 0;
	pthread_mutex_unlock(&rw_back_lock);
	if (none) {
		return;
	}
	for (DtvMetalWork *work in _work) {
		id targets[RW_MAX_BUFFERS] = { nil };
		unsigned count = [work dtvWrittenTextures:targets];

		for (unsigned i = 0; i < count; i++) {
			struct rw_back use;

			if ([targets[i] isKindOfClass:[DtvMetalTexture class]] &&
			    [[(DtvMetalTexture *)targets[i] dtvWriteBackTexture] dtvBack:&use]) {
				rw_back_wait(use, true);
			}
		}
#define RW_WAIT_USE(field) do { \
	struct rw_back use = { .key = (uint64_t)(uintptr_t)work->field }; \
	if ([work->field isKindOfClass:[DtvMetalBuffer class]] || \
	    ([work->field isKindOfClass:[DtvMetalTexture class]] && \
	     [[(DtvMetalTexture *)work->field dtvWriteBackTexture] dtvBack:&use])) { \
		rw_back_wait(use, false); \
	} \
} while (0)
		RW_EACH_ID(RW_WAIT_USE);
#undef RW_WAIT_USE
	}
}

/* dtvmetal_async: what this buffer's work reads of memory that is not ours is taken now, while its owner still
 * keeps it: every buffer over a caller's pages that the work names, by itself or under a texture. The list is the
 * one -retainResources goes by, so a field added to the work is taken too. */
- (void)dtvTakeCallerBytes
{
	static unsigned commits;
	unsigned commit = __atomic_add_fetch(&commits, 1, __ATOMIC_RELAXED);

	for (DtvMetalWork *work in _work) {
#define RW_TAKE(field) rw_take_caller_bytes(work->field, commit)
		RW_EACH_ID(RW_TAKE);
#undef RW_TAKE
	}
}

/*
 * The IOSurfaces behind every texture a recorded work names -- bound to sample, or drawn
 * into -- are in use from the recording of the work until the command buffer completes: what
 * a GPU driver of Apple's says of a surface an unfinished command buffer reads or renders
 * to, and what a surface pool asks (IOSurfaceIsInUse) before it hands a surface back to its
 * producer. A video frame shown out of order is the case this holds: the producer may not
 * take the surface back while a recorded draw still samples it, and the copy a texture is
 * made of is taken when the draw RUNS, not when it is recorded. Each surface is held once,
 * however many of the buffer's works name it; -dtvSurfacesDone gives the counts back before
 * the completed handlers run, and -dealloc does when the buffer is dropped.
 */
- (void)dtvHoldSurfaceOf:(id)object
{
	IOSurfaceRef surfaces[2];
	unsigned n = 0;

	if (![object isKindOfClass:[DtvMetalTexture class]]) {
		return;
	}
	/* the surface the texture is a copy of or imported over, and the same through the
	 * texture a view views (dtvWriteBackTexture) */
	surfaces[n++] = [(DtvMetalTexture *)object dtvWrittenSurface];
	surfaces[n++] = [[(DtvMetalTexture *)object dtvWriteBackTexture] dtvWrittenSurface];
	for (unsigned i = 0; i < n; i++) {
		IOSurfaceRef surface = surfaces[i];

		if (surface == NULL ||
		    (_inUse != nil && [_inUse indexOfObjectIdenticalTo:(id)surface] != NSNotFound)) {
			continue;
		}
		if (_inUse == nil) {
			_inUse = [[NSMutableArray alloc] init];
		}
		[_inUse addObject:(id)surface];
		IOSurfaceIncrementUseCount(surface);
	}
}

/* Every texture field of the work: what is sampled, and what is drawn or cleared into. */
- (void)dtvHoldSurfacesOf:(DtvMetalWork *)work
{
	for (unsigned i = 0; i < work->textureCount && i < RW_MAX_BUFFERS; i++) {
		[self dtvHoldSurfaceOf:work->textures[i]];
	}
	for (unsigned i = 0; i < work->colorCount && i < 8; i++) {
		[self dtvHoldSurfaceOf:work->color[i]];
	}
	[self dtvHoldSurfaceOf:work->depth];
	[self dtvHoldSurfaceOf:work->blitFrom];
	[self dtvHoldSurfaceOf:work->blitTo];
}

/* dtvmetal_async=2: whether this buffer writes a surface back, which is what makes -commit
 * wait for it. The surfaces themselves are already in use from -recordWork:. */
- (BOOL)dtvWritesSurface
{
	for (DtvMetalWork *work in _work) {
		id targets[RW_MAX_BUFFERS] = { nil };
		unsigned count = [work dtvWrittenTextures:targets];

		for (unsigned i = 0; i < count; i++) {
			if ([targets[i] isKindOfClass:[DtvMetalTexture class]] &&
			    [[(DtvMetalTexture *)targets[i] dtvWriteBackTexture] dtvWrittenSurface] != NULL) {
				return YES;
			}
		}
	}
	return NO;
}

- (void)dtvSurfacesDone
{
	for (id surface in _inUse) {
		IOSurfaceDecrementUseCount((IOSurfaceRef)surface);
	}
	[_inUse release];
	_inUse = nil;
}

/* dtvmetal_async: -waitUntilCompleted and (mode 2) -waitUntilScheduled wait for the run first. */
- (void)dtvWaitRan:(const char *)what
{
	[self dtvWait:_ran for:what];
}

- (void)dtvWait:(dispatch_group_t)end for:(const char *)what
{
	if (end == nil) {
		return;
	}
	uint64_t t0 = mach_absolute_time();

	dispatch_group_wait(end, DISPATCH_TIME_FOREVER);
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	uint64_t ms = (mach_absolute_time() - t0) * tb.numer / tb.denom / 1000000ull;
	if (ms >= 1000) {
		static unsigned said;
		unsigned n = __atomic_fetch_add(&said, 1, __ATOMIC_RELAXED);

		if (n < 40 || n % 50 == 0) {
			char who[96];

			rw_print("dtvmetal_async: -%s waited %llu ms for its buffer's run (%s)\n", what,
			         (unsigned long long)ms, rw_thread_say(who, sizeof(who)));
		}
	}
}

/*
 * dtvmetal_ctrace=N: the first N compute dispatches of this process, traced line by line.
 *
 * WHY. On the Pi 5 the macOS 27 window server dispatches a few compute kernels (a pair of
 * 15x1x1 then 9x1x1 threadgroups of 16 threads on a 240x135 RGBA32Float image, m27-desk-8).
 * On softpipe the desktop draws right and on v3d the wallpaper comes out black, and nothing
 * can be said about which side is wrong until the two runs can be read side by side: which
 * kernel ran, what was bound where, and what the bound textures and buffers held before and
 * after it. So every line below carries the dispatch's number and the same fields in the same
 * order, and a softpipe log and a v3d log are compared line by line.
 *
 * WHEN OFF it costs one load of a static int and one compare per dispatch: the boot argument
 * is read once, and nothing is read, allocated or formatted.
 *
 * The texels are read with rwa_texture_read and not with -[DtvMetalTexture getBytes:...]:
 * -dtvRunWork holds the context lock (rw_pipe_enter) and -getBytes: takes it again.
 * A traced dispatch is waited for (rwa_finish) before its "out" lines, so that they read the kernel's
 * own output and their microseconds are the dispatch's own.
 */
#define RW_CTRACE_READ_MAX  (64u << 20)   /* a texture bigger than this is named, not read */
#define RW_CTRACE_DUMP_MAX  (4u << 20)    /* ... and one bigger than this is not dumped */
#define RW_CTRACE_DIR       "/private/var/tmp/dtvmetal-ctrace"

/* The boot argument, read once: N, 0 for absent or 0, and one line saying what is on when it
 * is. The key has to start the arguments or follow a space, as rw_xr_clamp_enabled's does. */
static unsigned
rw_ctrace_max(void)
{
	static long max = -1;

	if (max < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		max = 0;
		if (dtv_boot_args(args, &size) == 0 &&
		    (at = strstr(args, "dtvmetal_ctrace=")) != NULL && (at == args || at[-1] == ' ') &&
		    at[strlen("dtvmetal_ctrace=")] >= '0' &&
		    at[strlen("dtvmetal_ctrace=")] <= '9') {
			max = strtol(at + strlen("dtvmetal_ctrace="), NULL, 10);
			if (max < 0) {
				max = 0;
			}
			if (max > 0) {
				rw_print("dtvmetal_ctrace=%ld: the first %ld compute dispatches of this "
				         "process are traced (diagnosis only)\n", max, max);
			}
		}
	}
	return (unsigned)max;
}

/* dtvmetal_ctrace_dump=1: the texels themselves as files beside the lines, for a diff that
 * a person can read with a tool that knows the row. Off unless asked for, since it writes a
 * megabyte a dispatch. */
static bool
rw_ctrace_dump_enabled(void)
{
	static int enabled = -1;

	if (enabled < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		enabled = dtv_boot_args(args, &size) == 0 &&
		    (at = strstr(args, "dtvmetal_ctrace_dump=")) != NULL &&
		    (at == args || at[-1] == ' ') &&
		    at[strlen("dtvmetal_ctrace_dump=")] == '1';
	}
	return enabled;
}

/* Which dispatch this is, from 1, for the whole process and not a thread: the window server
 * dispatches from more than one, and a per-thread number would give two dispatches the same
 * name in one log. */
static unsigned
rw_ctrace_number(void)
{
	static unsigned serial;

	return __atomic_add_fetch(&serial, 1, __ATOMIC_RELAXED);
}

/* One traced dispatch: its number, and what the "before" phase read, so that the "after"
 * phase can say what changed. A bit per index, because a texture that could not be read has
 * no hash to compare and must not be said to be unchanged. */
struct rw_ctrace {
	unsigned k;
	uint32_t textures, buffers;
	uint64_t tex_hash[RW_MAX_BUFFERS];
	uint64_t buf_hash[RW_MAX_BUFFERS];
};

/* The texels of one traced texture, level 0 slice 0: what was read and what it held. */
struct rw_ctrace_image {
	uint8_t *texels;      /* rows of `row` bytes, or NULL when it could not be read */
	size_t row, bytes;
	struct rw_ct_stats stats;
};

/* dtvmetal_ctrace_dump=1: the bytes of one read, to PID-K-tI-in.raw or ...-out.raw. A failure
 * is said once and is never fatal: a trace that cannot write a file still says what it read. */
static void
rw_ctrace_dump(unsigned k, unsigned index, const char *what, const void *bytes, size_t size,
               id texture, size_t row)
{
	static bool failed;
	char path[192];
	const uint8_t *at = bytes;
	size_t left = size;
	int fd;

	if (!rw_ctrace_dump_enabled() || size == 0 || size > RW_CTRACE_DUMP_MAX) {
		return;
	}
	/* it is there after the first file; a lost race with another process's mkdir is the
	 * same answer as making it */
	(void)mkdir(RW_CTRACE_DIR, 01777);
	snprintf(path, sizeof(path), "%s/%d-%u-t%u-%s.raw", RW_CTRACE_DIR, (int)getpid(), k, index,
	         what);
	fd = open(path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
	if (fd < 0) {
		if (!failed) {
			failed = true;
			rw_print("ctrace: cannot write %s: %s; nothing more is dumped by this "
			         "process\n", path, strerror(errno));
		}
		return;
	}
	while (left > 0) {
		ssize_t n = write(fd, at, left);

		if (n <= 0) {
			break;
		}
		at += n;
		left -= (size_t)n;
	}
	close(fd);
	if (left != 0) {
		if (!failed) {
			failed = true;
			rw_print("ctrace: %s was written only in part: %s; nothing more is dumped "
			         "by this process\n", path, strerror(errno));
		}
		return;
	}
	rw_print("ctrace %u: tex[%u] dumped %s (%lux%lu format %lu, row %zu bytes)\n", k, index,
	         path, (unsigned long)[texture width], (unsigned long)[texture height],
	         (unsigned long)[texture pixelFormat], row);
}

/* Read level 0, slice 0 of one bound texture, tightly packed, and its statistics. NULL with
 * the reason already said when it cannot be read: a format this driver's decoder does not
 * know (rather than reading it as something else), more than 64 MiB, or the library's own
 * refusal. */
static struct rw_ctrace_image
rw_ctrace_read(id texture, unsigned index, unsigned k, const char *what)
{
	struct rw_ctrace_image image;
	unsigned width = (unsigned)[texture width];
	unsigned height = (unsigned)[texture height];
	unsigned format = (unsigned)[texture pixelFormat];
	unsigned bpp = rw_ct_bytes_per_texel(format);
	unsigned origin[3] = { 0, 0, 0 };
	unsigned size[3] = { width, height, 1 };
	char why[256] = "";

	memset(&image, 0, sizeof(image));
	if (width == 0 || height == 0) {
		rw_print("ctrace %u: tex[%u] %s: not read: %ux%u texels\n", k, index, what, width,
		         height);
		return image;
	}
	if (bpp == 0) {
		rw_print("ctrace %u: tex[%u] %s: not read: format %u\n", k, index, what, format);
		return image;
	}
	image.row = (size_t)width * bpp;
	image.bytes = image.row * height;
	if (image.bytes > RW_CTRACE_READ_MAX) {
		rw_print("ctrace %u: tex[%u] %s: not read: %zu bytes\n", k, index, what, image.bytes);
		return image;
	}
	image.texels = malloc(image.bytes);
	if (image.texels == NULL) {
		rw_print("ctrace %u: tex[%u] %s: not read: %zu bytes of memory\n", k, index, what,
		         image.bytes);
		return image;
	}
	if (mesa.texture_read == NULL ||
	    MESA(texture_read, [texture mesaTexture], 0, 0, origin, size, image.texels, image.row,
	         why, sizeof(why)) != 0) {
		rw_print("ctrace %u: tex[%u] %s: not read: %s\n", k, index, what,
		         why[0] != '\0' ? why : "this library has no rwa_texture_read");
		free(image.texels);
		image.texels = NULL;
		return image;
	}
	rw_ct_stats(image.texels, width, height, image.row, format, &image.stats);
	return image;
}

/* One bound buffer before the dispatch: its length, the offset it was bound at, the hash of
 * the bytes the kernel can reach through it, and -- for a small one -- those bytes as words. */
static void
rw_ctrace_buffer_in(id buffer, unsigned index, size_t offset, unsigned k, uint64_t *hash)
{
	NSUInteger length = [buffer length];

	rw_wait_to_read(buffer);
	const uint8_t *bytes = [buffer contents];
	size_t have = length > offset ? (size_t)length - offset : 0;

	*hash = bytes != NULL ? rw_ct_hash(bytes + offset, have) : rw_ct_hash("", 0);
	rw_print("ctrace %u: buf[%u] length %lu offset %zu hash %016llx\n", k, index,
	         (unsigned long)length, offset, (unsigned long long)*hash);
	if (bytes == NULL || have == 0 || have > 256) {
		return;
	}
	/*
	 * A small buffer is a kernel's arguments, and whether the two runs got the same ones is
	 * the first question: the words and the floats those words are, since a counter, a size
	 * and a fill colour are all four bytes in there and which of them a value is, is the
	 * kernel's. Two lines and not one: sixteen words and sixteen floats do not fit one
	 * 512-byte line.
	 */
	{
		char words[256] = "";
		char floats[320] = "";
		size_t count = MIN(have, (size_t)64) / 4;

		if (count == 0) {
			return;   /* fewer than four bytes: a word of them would read past the end */
		}
		for (size_t i = 0; i < count; i++) {
			uint32_t word;
			float as_float;

			memcpy(&word, bytes + offset + 4 * i, sizeof(word));
			memcpy(&as_float, &word, sizeof(as_float));
			snprintf(words + strlen(words), sizeof(words) - strlen(words), "%s%08x",
			         i != 0 ? " " : "", word);
			snprintf(floats + strlen(floats), sizeof(floats) - strlen(floats), "%s%g",
			         i != 0 ? " " : "", (double)as_float);
		}
		rw_print("ctrace %u: buf[%u] words %s\n", k, index, words);
		rw_print("ctrace %u: buf[%u] floats %s\n", k, index, floats);
	}
}

/* The same buffer afterwards: whether the kernel wrote it. */
static void
rw_ctrace_buffer_out(id buffer, unsigned index, size_t offset, unsigned k, uint64_t before)
{
	NSUInteger length = [buffer length];

	rw_wait_to_read(buffer);
	const uint8_t *bytes = [buffer contents];
	size_t have = length > offset ? (size_t)length - offset : 0;
	uint64_t now = bytes != NULL ? rw_ct_hash(bytes + offset, have) : rw_ct_hash("", 0);

	rw_print("ctrace %u: buf[%u] out hash %016llx (%s)\n", k, index,
	         (unsigned long long)now, now == before ? "unchanged" : "changed");
}

/* `tg 0:1024,1:256`, on as many lines as it takes: thirty-two entries of eleven characters do
 * not fit one line beside a kernel's name, and truncating them would hide the one that
 * matters. */
static void
rw_ctrace_say_tg(unsigned k, const char *items)
{
	char line[384] = "";
	const char *at = items;

	while (*at != '\0') {
		const char *comma = strchr(at, ',');
		size_t n = comma != NULL ? (size_t)(comma - at) : strlen(at);
		size_t have = strlen(line);

		if (have != 0 && have + n + 2 > sizeof(line)) {
			rw_print("ctrace %u: tg %s\n", k, line);
			line[0] = '\0';
			have = 0;
		}
		snprintf(line + have, sizeof(line) - have, "%s%.*s", have != 0 ? "," : "", (int)n, at);
		at = comma != NULL ? comma + 1 : at + n;
	}
	if (line[0] != '\0') {
		rw_print("ctrace %u: tg %s\n", k, line);
	}
}

/* Everything about a dispatch that has to be said before it runs: which kernel, at what
 * geometry, with what bound, and what the bound textures and buffers hold. */
static void
rw_ctrace_before(DtvMetalWork *work, struct rw_ctrace *seen)
{
	const char *fn = [work->pipeline dtvName];
	const char *label = [work->pipeline dtvLabel];
	unsigned k = seen->k;
	char all[512] = "";
	char tg[128] = "";
	char line[400];
	bool carried = false;   /* whether the main line already named the threadgroup memory */
	int n;

	/* the threadgroup memory, by index, which only a kernel that declares one has */
	for (unsigned i = 0; i < 32; i++) {
		if (work->threadgroupBytes[i] == 0) {
			continue;
		}
		snprintf(all + strlen(all), sizeof(all) - strlen(all), "%s%u:%u",
		         all[0] != '\0' ? "," : "", i, work->threadgroupBytes[i]);
	}
	if (strlen(all) < sizeof(tg)) {
		snprintf(tg, sizeof(tg), "%s", all);
	}
	n = snprintf(line, sizeof(line),
	             "ctrace %u: fn %s label %s groups %ux%ux%u size %ux%ux%u threads %ux%ux%u"
	             "%s%s%s", k, fn, label, work->groups[0], work->groups[1], work->groups[2],
	             work->size[0], work->size[1], work->size[2], work->threads[0],
	             work->threads[1], work->threads[2], tg[0] != '\0' ? " tg " : "", tg,
	             work->indirectBuffer != nil ? " indirect" : "");
	if (n < 0 || n >= (int)sizeof(line)) {
		/* the name and the geometry on two lines rather than a truncated name: which
		 * kernel ran is the one thing this trace cannot lose */
		rw_print("ctrace %u: fn %s label %s\n", k, fn, label);
		rw_print("ctrace %u: groups %ux%ux%u size %ux%ux%u threads %ux%ux%u%s\n", k,
		         work->groups[0], work->groups[1], work->groups[2], work->size[0],
		         work->size[1], work->size[2], work->threads[0], work->threads[1],
		         work->threads[2], work->indirectBuffer != nil ? " indirect" : "");
	} else {
		rw_print("%s\n", line);
		carried = tg[0] != '\0';
	}
	if (!carried && all[0] != '\0') {
		rw_ctrace_say_tg(k, all);   /* more threadgroup memory than one line holds */
	}
	for (unsigned i = 0; i < work->count && i < RW_MAX_BUFFERS; i++) {
		if (work->buffers[i] == nil) {
			continue;
		}
		rw_ctrace_buffer_in(work->buffers[i], i, work->bufferOffsets[i], k,
		                    &seen->buf_hash[i]);
		seen->buffers |= 1u << i;
	}
	for (unsigned i = 0; i < work->textureCount && i < RW_MAX_BUFFERS; i++) {
		struct rw_ctrace_image image;
		char stats[448];

		if (work->textures[i] == nil) {
			continue;
		}
		rw_print("ctrace %u: tex[%u] %lux%lux%lu format %lu type %lu levels %lu usage %lu\n",
		         k, i, (unsigned long)[work->textures[i] width],
		         (unsigned long)[work->textures[i] height],
		         (unsigned long)[work->textures[i] depth],
		         (unsigned long)[work->textures[i] pixelFormat],
		         (unsigned long)[work->textures[i] textureType],
		         (unsigned long)[work->textures[i] mipmapLevelCount],
		         (unsigned long)[work->textures[i] usage]);
		image = rw_ctrace_read(work->textures[i], i, k, "in");
		if (image.texels == NULL) {
			continue;
		}
		rw_ct_format_stats(&image.stats, stats, sizeof(stats));
		rw_print("ctrace %u: tex[%u] in: %s\n", k, i, stats);
		seen->textures |= 1u << i;
		seen->tex_hash[i] = image.stats.hash;
		rw_ctrace_dump(k, i, "in", image.texels, image.bytes, work->textures[i], image.row);
		free(image.texels);
	}
	{
		char at[160] = "";

		for (unsigned i = 0; i < work->samplerCount && i < RW_MAX_BUFFERS; i++) {
			if (work->samplers[i] == nil) {
				continue;
			}
			snprintf(at + strlen(at), sizeof(at) - strlen(at), "%s%u",
			         at[0] != '\0' ? "," : "", i);
		}
		if (at[0] != '\0') {
			rw_print("ctrace %u: samplers at %s\n", k, at);
		}
	}
}

/* And everything that has to be said after it: whether it ran, how long it took, and what the
 * bound memory holds now. rwa_dispatch_buffers has waited for the GPU by now. */
static void
rw_ctrace_after(DtvMetalWork *work, struct rw_ctrace *seen, int rc, uint64_t micros)
{
	unsigned k = seen->k;

	rw_print("ctrace %u: rc %d in %llu us\n", k, rc, (unsigned long long)micros);
	for (unsigned i = 0; i < RW_MAX_BUFFERS; i++) {
		if ((seen->textures & (1u << i)) == 0) {
			continue;
		}
		{
			struct rw_ctrace_image image = rw_ctrace_read(work->textures[i], i, k, "out");
			char stats[448];

			if (image.texels == NULL) {
				continue;
			}
			rw_ct_format_stats(&image.stats, stats, sizeof(stats));
			rw_print("ctrace %u: tex[%u] out: %s (%s)\n", k, i, stats,
			         image.stats.hash == seen->tex_hash[i] ? "unchanged" : "changed");
			rw_ctrace_dump(k, i, "out", image.texels, image.bytes, work->textures[i],
			               image.row);
			free(image.texels);
		}
	}
	for (unsigned i = 0; i < RW_MAX_BUFFERS; i++) {
		if ((seen->buffers & (1u << i)) == 0) {
			continue;
		}
		rw_ctrace_buffer_out(work->buffers[i], i, work->bufferOffsets[i], k,
		                     seen->buf_hash[i]);
	}
}

/*
 * dtvmetal_dtrace=N: the draws of this process, line by line, in a file of the process's own.
 *
 * WHY. The wallpaper of the macOS 27 window server is a photograph another process hands it in
 * an IOSurface, and on the Pi 5 the same binaries draw it on some boots and draw black on
 * others. macOS's own log says the photograph's layer was set as the wallpaper on a black boot
 * too, and none of the plug-in's present messages separates the two kinds of boot. So one boot
 * has to answer two questions no line of the console can:
 *
 *   - which draws SAMPLE the photograph, into which target, and whether a later draw of the
 *     same command buffer writes that target again and loses it;
 *   - whether the COPY of a surface is stale. On this kernel the plug-in cannot hand a surface's
 *     memory to the GPU, so a texture over a surface is a copy of it (-copyFromSurface:), and
 *     the copy is refreshed only when a draw asks for the texture (-mesaTexture). A photograph
 *     that lands after the last draw that samples it leaves the copy black, and nothing says
 *     so: the draw's own line says "the copy is black", which is true and useless.
 *
 * The console is a 115200 baud UART and cannot carry this: one draw's block is a few hundred
 * bytes, and a frame of the window server has dozens of draws. So the detail goes to
 * /private/var/tmp/dtvmetal-dtrace/PID.log, written with one write(2) per draw -- the board's
 * power is cut at the end of a run, and stdio would lose the last block -- fsynced at most once
 * a second, and the console gets one terse line per NEW signature (a draw seen for the first
 * time, a target whose content changed) and the one finding the whole trace is for: STALE.
 *
 * WHEN OFF it costs one compare per draw: the boot arguments are read once, and nothing is
 * allocated, read or formatted.
 *
 * LEVEL 2 also reads a draw's target after that draw, which means finishing the GPU's work draw
 * by draw. The library submits a command buffer's draws together and waits for them once
 * (rwa_draw_wait), and a finish per draw splits those jobs: level 2 can CHANGE THE PICTURE. A
 * boot at level 1 and a boot at level 1 are what get compared; level 2 is for asking what one
 * draw wrote.
 */
#define RW_DTRACE_DIR        "/private/var/tmp/dtvmetal-dtrace"
#define RW_DTRACE_MAX        (48u << 20)   /* the log stops here: one line, then nothing */
#define RW_DTRACE_BLOCK      (24u << 10)   /* one draw's block of text */
#define RW_DTRACE_SAMPLE_MAX (8u << 20)    /* the packed bands of one image */
#define RW_DTRACE_DUMP_MAX   (16u << 20)   /* the full texels of one image, dumped */
#define RW_DTRACE_DUMPS      60u           /* the most images one process writes */
#define RW_DTRACE_LINES      300u          /* the most console lines one process prints */
#define RW_DTRACE_COPIES     32u           /* the surfaces whose copies are watched */
#define RW_DTRACE_TARGETS    16u           /* a command buffer's distinct colour targets */
#define RW_DTRACE_PRINTED    32u           /* the targets the console has said something of */
#define RW_DTRACE_MIN_WIDTH  200u          /* a surface smaller than this in either direction */
#define RW_DTRACE_MIN_HEIGHT 100u          /* ... is an icon, and is not watched */

static int rw_dtrace_level(void);
static int rw_dtrace_dump(void);
static void rw_dtrace_copies_check(void);

/*
 * This process's trace, opened once on its first line: a directory everybody can write to
 * (01777, as /tmp is) and a file of 0644 that was not there before (rw_ct_open_new: a pid comes
 * back from one boot to the next, and the second boot's trace must not take the first's). -1 with
 * the reason said ONCE when it cannot be opened, and the trace then says what it reads to the
 * console only: a trace that cannot write a file is never fatal.
 *
 * rw_dtrace_stem is the file's name without its ".log", which the images dtvmetal_dtrace_dump=1
 * leaves beside it start with.
 */
static char rw_dtrace_stem[128];

static int
rw_dtrace_file(void)
{
	static int fd = -2;

	if (fd == -2) {
		(void)mkdir(RW_DTRACE_DIR, 01777);
		fd = rw_ct_open_new(RW_DTRACE_DIR, (int)getpid(), rw_dtrace_stem, sizeof(rw_dtrace_stem));
		if (fd < 0) {
			rw_print("dtrace: cannot write %s.log: %s; the draws of this process are traced to "
			         "the console only\n", rw_dtrace_stem, strerror(errno));
		}
	}
	return fd;
}

/*
 * One block of text, in ONE write(2). The board's power is cut at the end of a run, so what is
 * in the file has to be what was written and not what stdio still held; past 48 MiB the file
 * says "full" once and takes nothing more, and a write that went in part stops it the same way.
 *
 * The copies' timer writes its one line here too, from its own thread. A write(2) of a regular
 * file is one call either way, so two lines cannot interleave; the byte counter can be short by a
 * line under that race, which costs nothing an answer depends on.
 */
static void
rw_dtrace_write(const char *text, size_t len)
{
	static size_t bytes;
	static bool full;
	static bool said;
	int fd = rw_dtrace_file();

	if (len == 0 || full || fd < 0) {
		return;
	}
	if (bytes + len > RW_DTRACE_MAX) {
		full = true;
		(void)write(fd, "full\n", 5);
		return;
	}
	if (write(fd, text, len) != (ssize_t)len) {
		full = true;
		if (!said) {
			said = true;
			rw_print("dtrace: %s.log was written only in part: %s; nothing more is written "
			         "to it\n", rw_dtrace_stem, strerror(errno));
		}
		return;
	}
	bytes += len;
}

/*
 * The file is on the board's disk and the power is cut at the end of a run, so a traced command
 * buffer ends with an fsync -- at most one a second, since a frame is 16 ms and an fsync a frame
 * would cost the frame instead of the trace.
 */
static void
rw_dtrace_sync(void)
{
	static mach_timebase_info_data_t tb;
	static uint64_t synced;
	uint64_t now;
	int fd = rw_dtrace_file();

	if (fd < 0) {
		return;
	}
	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	now = mach_absolute_time();
	if (synced != 0 && (now - synced) * tb.numer / tb.denom < 1000000000ull) {
		return;
	}
	synced = now;
	(void)fsync(fd);
}

/* `[1234.567]`: uptime with milliseconds, so that a line can be put beside the kernel's own log
 * and beside a screenshot of what was on the screen. */
static void
rw_dtrace_stamp(char *out, size_t size)
{
	static mach_timebase_info_data_t tb;
	uint64_t ns;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	ns = mach_absolute_time() * tb.numer / tb.denom;
	snprintf(out, size, "[%llu.%03llu]", ns / 1000000000ull, ns / 1000000ull % 1000ull);
}

/* How long ago a mach time was, in milliseconds and in seconds: a copy's age, which is what
 * says that nothing has looked at it since it was taken. */
static uint64_t
rw_dtrace_ms_since(uint64_t at)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return at == 0 ? 0 : (mach_absolute_time() - at) * tb.numer / tb.denom / 1000000ull;
}

/*
 * Command buffers, draws and textures are numbered for the whole process and from 1: the window
 * server draws from more than one thread, and a per-thread number would give two draws one name
 * in one file. Nothing is counted while the trace is off -- the numbers are the trace's own, so
 * off costs the compare that skips all of this.
 */
static unsigned
rw_dtrace_cb_number(void)
{
	static unsigned serial;

	return __atomic_add_fetch(&serial, 1, __ATOMIC_RELAXED);
}

/* One sequence for the draws, the clears and the blits of a command buffer, so a file reads in
 * the order the buffer ran. */
static unsigned
rw_dtrace_draw_number(void)
{
	static unsigned serial;

	return __atomic_add_fetch(&serial, 1, __ATOMIC_RELAXED);
}

static unsigned
rw_dtrace_texture_number(void)
{
	static unsigned serial;

	return __atomic_add_fetch(&serial, 1, __ATOMIC_RELAXED);
}

/*
 * Whether one more console line fits in this process's 300. The file carries everything; the
 * console is the UART a boot is read on, and a boot with a frame's worth of new draws would put
 * thousands of lines through it at 115200 baud, which is minutes of boot.
 */
static bool
rw_dtrace_room(void)
{
	static unsigned said;

	return __atomic_add_fetch(&said, 1, __ATOMIC_RELAXED) <= RW_DTRACE_LINES;
}

/*
 * The one buffer a line or a block is built in: a command buffer's whole run holds the context
 * lock, and only one of these is ever being built at a time. (The copies' timer, which must not
 * take that lock, builds its single line on its own stack.)
 */
static char rw_dtrace_text[RW_DTRACE_BLOCK];
static size_t rw_dtrace_text_at;

static void
rw_dtrace_text_reset(void)
{
	rw_dtrace_text_at = 0;
	rw_dtrace_text[0] = '\0';
}

/* snprintf at the end of that buffer, bounded: what makes a line that does not fit end in a NUL
 * rather than in the middle of a number. */
static void
rw_dtrace_add(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void
rw_dtrace_add(const char *fmt, ...)
{
	va_list ap;
	size_t room;
	int n;

	if (rw_dtrace_text_at >= sizeof(rw_dtrace_text)) {
		return;
	}
	room = sizeof(rw_dtrace_text) - rw_dtrace_text_at;
	va_start(ap, fmt);
	n = vsnprintf(rw_dtrace_text + rw_dtrace_text_at, room, fmt, ap);
	va_end(ap);
	if (n < 0) {
		rw_dtrace_text[rw_dtrace_text_at] = '\0';
		return;
	}
	rw_dtrace_text_at += (size_t)n < room ? (size_t)n : room - 1;
}

/* And the block, in one write. */
static void
rw_dtrace_flush(void)
{
	rw_dtrace_write(rw_dtrace_text, rw_dtrace_text_at);
}

/*
 * The bands of one image, read out of a texture or out of a surface and tightly packed one after
 * the other: the whole of a small image, and RW_CT_BANDS * RW_CT_BAND_ROWS rows of a tall one.
 * `stats` covers exactly that, so its hash is the image's SAMPLED hash and not a hash of every
 * texel -- the same 32 rows every boot, which is what makes two boots' lines comparable.
 */
struct rw_dtrace_image {
	uint8_t *texels;      /* NULL when it could not be read, with `why` saying why */
	size_t row, bytes;
	unsigned width, height, format, rows, bands;
	unsigned first[RW_CT_BANDS];
	struct rw_ct_stats stats;
	char why[96];
};

/*
 * The buffer and the geometry for an image of `width` by `height` texels of `format`: rows of
 * width * bpp bytes, `bands * rows` of them. A zero-sized image, a format this driver's decoder
 * does not know, more than RW_DTRACE_SAMPLE_MAX bytes or no memory leaves `texels` NULL and a
 * sentence in `why`, because a line about an image nobody could read still has to say which
 * image it was.
 */
static struct rw_dtrace_image
rw_dtrace_image_make(unsigned width, unsigned height, unsigned format)
{
	struct rw_dtrace_image image;
	unsigned bpp = rw_ct_bytes_per_texel(format);

	memset(&image, 0, sizeof(image));
	image.width = width;
	image.height = height;
	image.format = format;
	if (width == 0 || height == 0) {
		snprintf(image.why, sizeof(image.why), "not read: %ux%u texels", width, height);
		return image;
	}
	if (bpp == 0) {
		snprintf(image.why, sizeof(image.why), "not read: format %u", format);
		return image;
	}
	image.bands = rw_ct_bands(height, image.first, &image.rows);
	image.row = (size_t)width * bpp;
	image.bytes = image.row * image.rows * image.bands;
	if (image.bytes == 0 || image.bytes > RW_DTRACE_SAMPLE_MAX) {
		snprintf(image.why, sizeof(image.why), "not read: %zu bytes of bands", image.bytes);
		return image;
	}
	image.texels = malloc(image.bytes);
	if (image.texels == NULL) {
		snprintf(image.why, sizeof(image.why), "not read: %zu bytes of memory", image.bytes);
	}
	return image;
}

static void
rw_dtrace_image_stats(struct rw_dtrace_image *image)
{
	rw_ct_stats(image->texels, image->width, image->rows * image->bands, image->row,
	            image->format, &image->stats);
}

/*
 * Those bands of a texture, read through the library, which the caller's lock already covers:
 * a draw's sources and targets are read this way and never through -[DtvMetalTexture
 * getBytes:...], which would take that lock again. At level 1 nothing waits for the GPU first,
 * so a target an earlier draw of the same buffer wrote may still be in flight here; what the
 * buffer's own target lines read, after the finish, is what the GPU left.
 */
static int
rw_dtrace_image_texture(struct rw_dtrace_image *image, struct rwa_texture *texture,
                        unsigned level, unsigned slice)
{
	if (image->texels == NULL) {
		return 0;
	}
	if (texture == NULL || mesa.texture_read == NULL) {
		free(image->texels);
		image->texels = NULL;
		snprintf(image->why, sizeof(image->why), "not read: nothing bound");
		return 0;
	}
	for (unsigned b = 0; b < image->bands; b++) {
		const unsigned origin[3] = { 0, image->first[b], 0 };
		const unsigned size[3] = { image->width, image->rows, 1 };
		char why[64] = "";

		if (MESA(texture_read, texture, level, slice, origin, size,
		         image->texels + (size_t)b * image->rows * image->row, image->row, why,
		         sizeof(why)) != 0) {
			free(image->texels);
			image->texels = NULL;
			snprintf(image->why, sizeof(image->why), "not read: %s",
			         why[0] != '\0' ? why : "this library has no rwa_texture_read");
			return 0;
		}
	}
	rw_dtrace_image_stats(image);
	return 1;
}

/*
 * The same bands out of an IOSurface's own memory, read-only locked: that is the LIVE surface,
 * which is what the staleness of a copy is measured against. On the surface's own row bytes,
 * and only when the surface is at least the texture's size -- a smaller one is a different
 * image rather than a hash to compare.
 */
static int
rw_dtrace_image_surface(struct rw_dtrace_image *image, IOSurfaceRef surface)
{
	BOOL locked;
	const uint8_t *base;
	size_t row;

	if (image->texels == NULL || surface == NULL) {
		return 0;
	}
	locked = IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess;
	base = IOSurfaceGetBaseAddress(surface);
	row = IOSurfaceGetBytesPerRow(surface);
	if (base == NULL || row < image->row || IOSurfaceGetHeight(surface) < image->height) {
		if (locked) {
			IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
		}
		free(image->texels);
		image->texels = NULL;
		snprintf(image->why, sizeof(image->why), "not read: the surface is %zux%zu",
		         (size_t)IOSurfaceGetWidth(surface), (size_t)IOSurfaceGetHeight(surface));
		return 0;
	}
	for (unsigned b = 0; b < image->bands; b++) {
		for (unsigned y = 0; y < image->rows; y++) {
			memcpy(image->texels + ((size_t)b * image->rows + y) * image->row,
			       base + (size_t)(image->first[b] + y) * row, image->row);
		}
	}
	if (locked) {
		IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
	}
	rw_dtrace_image_stats(image);
	return 1;
}

/*
 * The surfaces whose copies are watched, between draws: a copy is only looked at when a draw
 * asks for it, so a photograph that lands after the last draw of a frame is never seen to have
 * arrived by any line a draw prints. This table holds the last RW_DTRACE_COPIES surfaces copied
 * in, with what their copies hold and when they were taken, and a timer of its own asks every
 * ten seconds whether the live surface has changed under one of them.
 *
 * Its own lock, and it is the only one it takes: the timer does not take the context lock,
 * touches no Mesa object and no DtvMetalTexture, and cannot delay a frame it is not part of.
 */
struct rw_dtrace_copy {
	IOSurfaceRef surface;   /* CFRetain'd while it is in the table */
	unsigned id, width, height, format, texture;
	uint64_t hash;          /* the bands of the copy, as it was taken */
	uint64_t at;            /* when the copy was taken */
	uint64_t told;          /* the live hash last reported, so a change is reported once */
	struct rw_ct_stats stats;
};

static os_unfair_lock rw_dtrace_copies_lock = OS_UNFAIR_LOCK_INIT;
static struct rw_dtrace_copy rw_dtrace_copies[RW_DTRACE_COPIES];
static unsigned rw_dtrace_copies_next;

/*
 * Every ten seconds, on a queue of its own: an entry whose live surface no longer hashes what
 * its copy does is reported, once per change. The surface is retained under the table's lock and
 * sampled outside it, so a draw that replaces the entry meanwhile is not waited for.
 */
static void
rw_dtrace_copies_check(void)
{
	for (unsigned i = 0; i < RW_DTRACE_COPIES; i++) {
		struct rw_dtrace_copy copy;
		IOSurfaceRef surface = NULL;
		struct rw_dtrace_image live;
		char now[160] = "";
		char then[160] = "";
		char line[400] = "";
		char record[448] = "";
		char stamp[32] = "";

		os_unfair_lock_lock(&rw_dtrace_copies_lock);
		copy = rw_dtrace_copies[i];
		if (copy.surface != NULL) {
			surface = (IOSurfaceRef)CFRetain(copy.surface);
		}
		os_unfair_lock_unlock(&rw_dtrace_copies_lock);
		if (surface == NULL) {
			continue;
		}
		live = rw_dtrace_image_make(copy.width, copy.height, copy.format);
		if (live.texels == NULL || !rw_dtrace_image_surface(&live, surface)) {
			free(live.texels);
			CFRelease(surface);
			continue;
		}
		if (live.stats.hash == copy.hash || live.stats.hash == copy.told) {
			free(live.texels);
			CFRelease(surface);
			continue;
		}
		/* reported once: the same change must not come back every ten seconds */
		os_unfair_lock_lock(&rw_dtrace_copies_lock);
		if (rw_dtrace_copies[i].id == copy.id && rw_dtrace_copies[i].hash == copy.hash) {
			rw_dtrace_copies[i].told = live.stats.hash;
		}
		os_unfair_lock_unlock(&rw_dtrace_copies_lock);
		rw_ct_format_means(&live.stats, now, sizeof(now));
		rw_ct_format_means(&copy.stats, then, sizeof(then));
		snprintf(line, sizeof(line),
		         "dtrace STALE s%u %ux%u f%u: live %s; the copy of tex %u, %llu s old, "
		         "has %s", copy.id, copy.width, copy.height, copy.format, now, copy.texture,
		         (unsigned long long)(rw_dtrace_ms_since(copy.at) / 1000ull), then);
		rw_print("%s\n", line);
		rw_dtrace_stamp(stamp, sizeof(stamp));
		snprintf(record, sizeof(record), "%s %s\n", stamp, line);
		rw_dtrace_write(record, strlen(record));
		free(live.texels);
		CFRelease(surface);
	}
}

/* The timer itself, started once, when the trace is turned on: a queue and a source of its own
 * for the process's life, as rw_submit_queue has its own. */
static void
rw_dtrace_stale_timer(void)
{
	static dispatch_once_t once;
	static dispatch_queue_t queue;
	static dispatch_source_t timer;

	dispatch_once(&once, ^{
		queue = dispatch_queue_create("com.darwintv.dtvmetal.dtrace", DISPATCH_QUEUE_SERIAL);
		timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);

		if (timer == NULL) {
			rw_print("dtrace: no timer for stale copies: a copy that goes stale between "
			         "draws is only said at the next draw\n");
			return;
		}
		dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC),
		                          10 * NSEC_PER_SEC, NSEC_PER_SEC);
		dispatch_source_set_event_handler(timer, ^{
			rw_dtrace_copies_check();
		});
		dispatch_resume(timer);
	});
}

/*
 * A surface whose copy a draw has just read, into that table: at least RW_DTRACE_MIN_WIDTH by
 * RW_DTRACE_MIN_HEIGHT pixels (a smaller one is an icon, and the photograph is not), and ONE
 * entry per surface -- the same texture is a source of every draw of a frame, and a surface
 * already in the table is updated in place rather than added a second time. Retained while it
 * is in the table and released when another surface takes its slot.
 */
static void
rw_dtrace_copy_note(IOSurfaceRef surface, unsigned format, const struct rw_ct_stats *stats,
                    unsigned width, unsigned height, unsigned texture, uint64_t at)
{
	unsigned id, slot = RW_DTRACE_COPIES;

	if (surface == NULL || width < RW_DTRACE_MIN_WIDTH || height < RW_DTRACE_MIN_HEIGHT) {
		return;
	}
	id = IOSurfaceGetID(surface);
	os_unfair_lock_lock(&rw_dtrace_copies_lock);
	for (unsigned i = 0; i < RW_DTRACE_COPIES; i++) {
		if (rw_dtrace_copies[i].surface != NULL && rw_dtrace_copies[i].id == id) {
			slot = i;
			break;
		}
	}
	if (slot == RW_DTRACE_COPIES) {
		slot = rw_dtrace_copies_next++ % RW_DTRACE_COPIES;
		if (rw_dtrace_copies[slot].surface != NULL) {
			CFRelease(rw_dtrace_copies[slot].surface);
		}
		rw_dtrace_copies[slot].surface = (IOSurfaceRef)CFRetain(surface);
		rw_dtrace_copies[slot].told = 0;
	}
	rw_dtrace_copies[slot].id = id;
	rw_dtrace_copies[slot].width = width;
	rw_dtrace_copies[slot].height = height;
	rw_dtrace_copies[slot].format = format;
	rw_dtrace_copies[slot].texture = texture;
	rw_dtrace_copies[slot].hash = stats->hash;
	rw_dtrace_copies[slot].at = at;
	rw_dtrace_copies[slot].stats = *stats;
	os_unfair_lock_unlock(&rw_dtrace_copies_lock);
}

/*
 * A surface this process DRAWS into, out of that table: the copy is then the newer of the two until
 * the command buffer writes it back, and the write-back changes the surface under the entry. What is
 * watched is what others write -- the display's own surfaces, read back as a backdrop, are not.
 */
static void
rw_dtrace_copy_forget(IOSurfaceRef surface)
{
	unsigned id;

	if (surface == NULL) {
		return;
	}
	id = IOSurfaceGetID(surface);
	os_unfair_lock_lock(&rw_dtrace_copies_lock);
	for (unsigned i = 0; i < RW_DTRACE_COPIES; i++) {
		if (rw_dtrace_copies[i].surface != NULL && rw_dtrace_copies[i].id == id) {
			CFRelease(rw_dtrace_copies[i].surface);
			memset(&rw_dtrace_copies[i], 0, sizeof(rw_dtrace_copies[i]));
		}
	}
	os_unfair_lock_unlock(&rw_dtrace_copies_lock);
}

/*
 * `ID sS WxH fF`: the number this texture prints as, the IOSurface it is a copy of (or `s-`),
 * its geometry and its format. Never a pointer: a pointer says nothing across two boots, and
 * nothing at all when two boots' logs are put side by side.
 */
static void
rw_dtrace_at(char *out, size_t size, id object)
{
	DtvMetalTexture *texture = [object isKindOfClass:[DtvMetalTexture class]] ? object : nil;
	size_t at = 0;
	IOSurfaceRef surface;

	if (size == 0) {
		return;
	}
	out[0] = '\0';
	if (texture == nil) {
		rw_ct_add(out, size, &at, "- s- %lux%lu f%lu", (unsigned long)[object width],
		          (unsigned long)[object height], (unsigned long)[object pixelFormat]);
		return;
	}
	surface = [texture dtvCopiedSurface];
	if (surface != NULL) {
		rw_ct_add(out, size, &at, "%u s%u", [texture dtvTraceId], IOSurfaceGetID(surface));
	} else {
		rw_ct_add(out, size, &at, "%u s-", [texture dtvTraceId]);
	}
	rw_ct_add(out, size, &at, " %ux%u f%u", (unsigned)[texture width],
	          (unsigned)[texture height], (unsigned)[texture pixelFormat]);
}

/*
 * The first `most` floats of a buffer at `offset`, and never a byte past its length: a draw's
 * vertex and fragment arguments are what says whether two runs of the same frame were given the
 * same numbers, and a rasteriser's own state is not.
 */
static void
rw_dtrace_floats(char *out, size_t size, id buffer, size_t offset, unsigned most)
{
	NSUInteger length = [buffer length];

	rw_wait_to_read(buffer);
	const uint8_t *bytes = [buffer contents];
	size_t count, at = 0;

	if (size == 0) {
		return;
	}
	out[0] = '\0';
	if (bytes == NULL || offset >= length) {
		rw_ct_add(out, size, &at, "-");
		return;
	}
	count = MIN((size_t)most, ((size_t)length - offset) / sizeof(float));
	if (count == 0) {
		rw_ct_add(out, size, &at, "-");
		return;
	}
	for (size_t i = 0; i < count; i++) {
		float value;

		memcpy(&value, bytes + offset + i * sizeof(float), sizeof(value));
		rw_ct_add(out, size, &at, "%s%.6g", i == 0 ? "" : " ", (double)value);
	}
}

/*
 * dtvmetal_dtrace_dump=1: the full texels of an image, tightly packed, once per distinct
 * sampled content -- an image of at least RW_DTRACE_MIN_WIDTH by RW_DTRACE_MIN_HEIGHT texels and
 * of at most RW_DTRACE_DUMP_MAX bytes, whose sampled texels are not all zero, and at most
 * RW_DTRACE_DUMPS images a process. Returns the file's name, for the line of the block it
 * belongs to, or NULL when nothing was written.
 */
static const char *
rw_dtrace_dump_image(const struct rw_dtrace_image *image, struct rwa_texture *texture,
                     unsigned level, unsigned slice)
{
	/* the content hashes already written, in the same open table as the console's signatures:
	 * the sampled hash is what says "this content, once" */
	static struct rw_ct_sigset dumped;
	static char path[192];
	static unsigned written;
	unsigned bpp = rw_ct_bytes_per_texel(image->format);
	const unsigned origin[3] = { 0, 0, 0 };
	unsigned size[3];
	size_t row, bytes;
	uint8_t *texels;
	char why[64] = "";
	int fd;

	if (!rw_dtrace_dump() || texture == NULL || image->texels == NULL || !image->stats.decoded) {
		return NULL;
	}
	if (written >= (unsigned)rw_dtrace_dump()) {
		return NULL;
	}
	if ((image->width < RW_DTRACE_MIN_WIDTH || image->height < RW_DTRACE_MIN_HEIGHT) &&
	    rw_named_here("dtvmetal_dtrace_only=") != 1) {
		return NULL;   /* of a program that was named, the small images too: an icon is one */
	}
	if (image->stats.zero_texels == image->stats.texels) {
		return NULL;   /* nothing was ever written into it */
	}
	row = (size_t)image->width * bpp;
	bytes = row * image->height;
	if (bpp == 0 || bytes == 0 || bytes > RW_DTRACE_DUMP_MAX) {
		return NULL;
	}
	if (!rw_ct_sigset_add(&dumped, image->stats.hash)) {
		return NULL;   /* this content is in a file already */
	}
	texels = malloc(bytes);
	if (texels == NULL) {
		return NULL;
	}
	size[0] = image->width;
	size[1] = image->height;
	size[2] = 1;
	if (mesa.texture_read == NULL ||
	    MESA(texture_read, texture, level, slice, origin, size, texels, row, why,
	         sizeof(why)) != 0) {
		free(texels);
		return NULL;
	}
	(void)mkdir(RW_DTRACE_DIR, 01777);
	(void)rw_dtrace_file();   /* which names the files of this process */
	snprintf(path, sizeof(path), "%s-%03u-%016llx-%ux%u-f%u.raw", rw_dtrace_stem, ++written,
	         (unsigned long long)image->stats.hash, image->width, image->height, image->format);
	fd = open(path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
	if (fd < 0) {
		static bool said;

		free(texels);
		if (!said) {
			said = true;
			rw_print("dtrace: cannot write %s: %s; nothing more is dumped by this "
			         "process\n", path, strerror(errno));
		}
		return NULL;
	}
	if (write(fd, texels, bytes) != (ssize_t)bytes) {
		static bool said;

		if (!said) {
			said = true;
			rw_print("dtrace: %s was written only in part: %s; nothing more is dumped by "
			         "this process\n", path, strerror(errno));
		}
	}
	close(fd);
	free(texels);
	return path;
}

/*
 * A source that is a copy of an IOSurface: the live surface itself, sampled on the same bands,
 * beside the copy the draw is about to sample. The two hashes differing means the copy is not
 * what the surface holds -- the photograph arrived after -mesaTexture refreshed the copy, or
 * after the draw that asked for it -- and the copy's age and the surface's seed then say which.
 */
static void
rw_dtrace_source_copy(id object, unsigned index, unsigned k, const struct rw_dtrace_image *copy)
{
	DtvMetalTexture *texture = [object isKindOfClass:[DtvMetalTexture class]] ? object : nil;
	IOSurfaceRef surface = texture != nil ? [texture dtvCopiedSurface] : NULL;
	struct rw_dtrace_image live;
	uint64_t at;

	if (surface == NULL || copy->texels == NULL) {
		return;
	}
	for (unsigned i = 0; rw_dtrace_running != NULL && i < rw_dtrace_running->count; i++) {
		if (rw_dtrace_running->target[i].object == object) {
			return;   /* drawn by this same buffer and not written back yet: newer, not stale */
		}
	}
	if (copy->format == (unsigned)MTLPixelFormatRGBA16Float && rw_xr_clamp_enabled()) {
		return;   /* dtvmetal_xrclamp=1 changes such a copy on purpose: it differs and is not stale */
	}
	at = [texture dtvCopiedAt];
	live = rw_dtrace_image_make(copy->width, copy->height, copy->format);
	if (live.texels != NULL && rw_dtrace_image_surface(&live, surface) &&
	    live.stats.hash != copy->stats.hash) {
		/* (the surfaces and contents already said: a source drawn every frame is said once) */
		static struct rw_ct_sigset told;
		const uint64_t what[2] = { IOSurfaceGetID(surface), live.stats.hash };
		char stats[448] = "";
		char brief[160] = "";
		unsigned seed = [texture dtvCopiedSeed];

		rw_ct_format_stats(&live.stats, stats, sizeof(stats));
		rw_dtrace_add("  src %u STALE: live %s, copied %llu ms ago, seed %u now %u\n", index,
		              stats, (unsigned long long)rw_dtrace_ms_since(at), seed,
		              IOSurfaceGetSeed(surface));
		/* and the console: this is the finding the whole trace is for */
		rw_ct_format_means(&live.stats, brief, sizeof(brief));
		if (rw_ct_sigset_add(&told, rw_ct_hash(what, sizeof(what))) && rw_dtrace_room()) {
			rw_print("dtrace cb %u draw %u src %u STALE s%u: live %s, copied %llu ms ago, "
			         "seed %u now %u\n", rw_dtrace_running->number, k, index,
			         IOSurfaceGetID(surface), brief,
			         (unsigned long long)rw_dtrace_ms_since(at), seed,
			         IOSurfaceGetSeed(surface));
		}
	}
	free(live.texels);
	rw_dtrace_copy_note(surface, copy->format, &copy->stats, copy->width, copy->height,
	                    [texture dtvTraceId], at);
}

/* The command buffer that is running, and the colour targets its work has written: the context
 * lock is held for the whole of a run, so one of these is not shared between two of them. */
struct rw_dtrace_target {
	id object;                    /* the colour attachment, alive with the buffer's work */
	struct rwa_texture *texture;  /* the texture it was bound as (no second -mesaTexture) */
	unsigned level, slice;
};

struct rw_dtrace_cb {
	unsigned number;
	unsigned count;
	struct rw_dtrace_target target[RW_DTRACE_TARGETS];
};

static struct rw_dtrace_cb *rw_dtrace_running;

static void
rw_dtrace_target_note(id object, struct rwa_texture *texture, unsigned level, unsigned slice)
{
	struct rw_dtrace_cb *cb = rw_dtrace_running;

	if (cb == NULL || object == nil) {
		return;
	}
	for (unsigned i = 0; i < cb->count; i++) {
		if (cb->target[i].object == object && cb->target[i].level == level &&
		    cb->target[i].slice == slice) {
			return;
		}
	}
	if ([object isKindOfClass:[DtvMetalTexture class]]) {
		rw_dtrace_copy_forget([(DtvMetalTexture *)object dtvCopiedSurface]);
	}
	if (cb->count == RW_DTRACE_TARGETS) {
		return;   /* more distinct targets than one traced buffer keeps */
	}
	cb->target[cb->count].object = object;
	cb->target[cb->count].texture = texture;
	cb->target[cb->count].level = level;
	cb->target[cb->count].slice = slice;
	cb->count++;
}

/* The targets the console has already said something about, by their sampled hash: the console
 * says a target happened and what it held, and repeats it only when what it holds changed. */
struct rw_dtrace_printed {
	unsigned texture, level, slice;
	uint64_t hash;
	int used;
};

static struct rw_dtrace_printed rw_dtrace_printed[RW_DTRACE_PRINTED];
static unsigned rw_dtrace_printed_next;

static bool
rw_dtrace_target_changed(unsigned texture, unsigned level, unsigned slice, uint64_t hash)
{
	unsigned slot = RW_DTRACE_PRINTED;

	for (unsigned i = 0; i < RW_DTRACE_PRINTED; i++) {
		if (rw_dtrace_printed[i].used == 0) {
			slot = i;
			continue;
		}
		if (rw_dtrace_printed[i].texture == texture && rw_dtrace_printed[i].level == level &&
		    rw_dtrace_printed[i].slice == slice) {
			if (rw_dtrace_printed[i].hash == hash) {
				return false;
			}
			rw_dtrace_printed[i].hash = hash;
			return true;
		}
	}
	if (slot == RW_DTRACE_PRINTED) {
		slot = rw_dtrace_printed_next++ % RW_DTRACE_PRINTED;
	}
	rw_dtrace_printed[slot].texture = texture;
	rw_dtrace_printed[slot].level = level;
	rw_dtrace_printed[slot].slice = slice;
	rw_dtrace_printed[slot].hash = hash;
	rw_dtrace_printed[slot].used = 1;
	return true;
}

/*
 * `cb C target ID sS WxH fF: <stats>` for one colour target, read after the GPU has finished the
 * work that wrote it -- and, with dtvmetal_dtrace_dump=1, the file its texels went to.
 */
static void
rw_dtrace_target_said(const char *what, id object, struct rwa_texture *texture, unsigned level,
                      unsigned slice)
{
	DtvMetalTexture *target = [object isKindOfClass:[DtvMetalTexture class]] ? object : nil;
	struct rw_dtrace_image image;
	char stamp[32];
	char at[80];
	char stats[448];

	rw_dtrace_stamp(stamp, sizeof(stamp));
	rw_dtrace_at(at, sizeof(at), object);
	image = rw_dtrace_image_make((unsigned)[object width], (unsigned)[object height],
	                             (unsigned)[object pixelFormat]);
	if (image.texels != NULL) {
		(void)rw_dtrace_image_texture(&image, texture, level, slice);
	}
	rw_dtrace_text_reset();
	if (image.texels == NULL) {
		rw_dtrace_add("%s %s %s: %s\n", stamp, what, at,
		              image.why[0] != '\0' ? image.why : "not read");
		rw_dtrace_flush();
		free(image.texels);
		return;
	}
	rw_ct_format_stats(&image.stats, stats, sizeof(stats));
	rw_dtrace_add("%s %s %s: %s\n", stamp, what, at, stats);
	{
		const char *dumped = rw_dtrace_dump_image(&image, texture, level, slice);

		if (dumped != NULL) {
			rw_dtrace_add("  dumped %s\n", dumped);
		}
	}
	rw_dtrace_flush();
	if (rw_dtrace_target_changed(target != nil ? [target dtvTraceId] : 0, level, slice,
	                             image.stats.hash) &&
	    rw_dtrace_room()) {
		char brief[160];

		rw_ct_format_means(&image.stats, brief, sizeof(brief));
		rw_print("dtrace %s %s %s\n", what, at, brief);
	}
	free(image.texels);
}

/* dtvmetal_dtrace=2: each of a draw's colour targets, read after that draw -- the caller has
 * finished the GPU's work first, since the library submits a buffer's draws together. */
static void
rw_dtrace_after_draw(DtvMetalWork *work, struct rwa_texture *const *colour, unsigned k)
{
	char what[80];

	if (rw_dtrace_running == NULL) {
		return;
	}
	for (unsigned i = 0; i < work->colorCount && i < 8; i++) {
		if (work->color[i] == nil) {
			continue;
		}
		snprintf(what, sizeof(what), "cb %u after draw %u target", rw_dtrace_running->number,
		         k);
		rw_dtrace_target_said(what, work->color[i], colour[i], work->colorLevel[i],
		                      work->colorSlice[i]);
	}
}

/* What each of the buffer's colour targets holds now, after its finish and BEFORE the copies are
 * written back to their surfaces: what is read is what the GPU wrote there. */
static void
rw_dtrace_targets(void)
{
	struct rw_dtrace_cb *cb = rw_dtrace_running;

	if (cb == NULL) {
		return;
	}
	for (unsigned i = 0; i < cb->count; i++) {
		char what[64];

		snprintf(what, sizeof(what), "cb %u target", cb->number);
		rw_dtrace_target_said(what, cb->target[i].object, cb->target[i].texture,
		                      cb->target[i].level, cb->target[i].slice);
	}
}

/* What a pipeline does with each colour target it has: format, blend factors and operations, mask. */
static void
rw_blend_text(char *out, size_t size, MTLRenderPipelineDescriptor *descriptor)
{
	size_t at = 0;

	out[0] = '\0';
	for (unsigned i = 0; i < 8; i++) {
		MTLRenderPipelineColorAttachmentDescriptor *a =
		    [[descriptor colorAttachments] objectAtIndexedSubscript:i];

		if (a == nil || [a pixelFormat] == MTLPixelFormatInvalid) {
			continue;
		}
		rw_ct_add(out, size, &at, " %u:f%u", i, (unsigned)[a pixelFormat]);
		if ([a isBlendingEnabled]) {
			rw_ct_add(out, size, &at, " %u/%u op %u, %u/%u op %u",
			          (unsigned)[a sourceRGBBlendFactor],
			          (unsigned)[a destinationRGBBlendFactor],
			          (unsigned)[a rgbBlendOperation],
			          (unsigned)[a sourceAlphaBlendFactor],
			          (unsigned)[a destinationAlphaBlendFactor],
			          (unsigned)[a alphaBlendOperation]);
		}
		rw_ct_add(out, size, &at, " mask 0x%x", (unsigned)[a writeMask]);
	}
}

/* The first indices of an indexed draw, and the last. */
static void
rw_dtrace_indices(DtvMetalWork *work)
{
	const size_t size = work->indexType == MTLIndexTypeUInt32 ? 4 : 2;
	const size_t length = [work->indexBuffer length];
	const uint8_t *bytes = [work->indexBuffer contents];

	rw_dtrace_add("  indices of %zu bytes +%zu:", size, (size_t)work->indexBufferOffset);
	for (unsigned i = 0; i < work->vertexCount; i++) {
		const size_t at = work->indexBufferOffset + i * size;
		uint32_t index = 0;

		if (i == 24 && work->vertexCount > 32) {
			rw_dtrace_add(" ...");
			i = work->vertexCount - 8;
			continue;
		}
		if (bytes == NULL || at + size > length) {
			rw_dtrace_add(" (past its %zu bytes)", length);
			break;
		}
		memcpy(&index, bytes + at, size);
		rw_dtrace_add(" %u", index);
	}
	rw_dtrace_add("\n");
}

/*
 * One draw, before it goes: the block in the file -- its pipeline and the pipeline's two
 * functions, its target, its clear, its viewport, scissor and vertex counts, and for each source
 * its identity and what its sampled bands hold -- and, for a signature the console has not said,
 * one terse line of it.
 *
 * The sources are read from the textures the draw itself bound (`textures`, which -mesaTexture
 * has already refreshed), so the trace never refreshes a copy at a moment of its own.
 */
static void
rw_dtrace_draw(DtvMetalWork *work, struct rwa_texture *const *colour,
               struct rwa_texture *const *textures, unsigned k)
{
	/* the signatures of the draw lines already on the console */
	static struct rw_ct_sigset seen;
	char stamp[32];
	char sig[4096];
	char brief[288];         /* (rw_print keeps 512 bytes of a line, its newline included) */
	size_t sig_at = 0, brief_at = 0;
	const char *label = ((DtvMetalRenderPipeline *)work->render)->_traceLabel;
	const char *names = ((DtvMetalRenderPipeline *)work->render)->_names;
	unsigned width = work->colorCount > 0 ? (unsigned)[work->color[0] width] : 0;
	unsigned height = work->colorCount > 0 ? (unsigned)[work->color[0] height] : 0;
	unsigned format = work->colorCount > 0 ? (unsigned)[work->color[0] pixelFormat] : 0;

	if (rw_dtrace_running == NULL) {
		return;
	}
	rw_dtrace_stamp(stamp, sizeof(stamp));
	rw_dtrace_text_reset();
	rw_ct_add(sig, sizeof(sig), &sig_at, "%s|%ux%u f%u|", label, width, height, format);
	brief[0] = '\0';
	rw_dtrace_add("%s cb %u draw %u %s (%s)", stamp, rw_dtrace_running->number, k, label,
	              names != NULL ? names : "-");
	if (work->colorCount > 0) {
		char target[80];

		rw_dtrace_at(target, sizeof(target), work->color[0]);
		rw_dtrace_add(" -> target %s level %u slice %u", target, work->colorLevel[0],
		              work->colorSlice[0]);
	} else {
		rw_dtrace_add(" -> target - (no colour attachment)");
	}
	rw_dtrace_add(" clear 0x%x (%.6g %.6g %.6g %.6g)", work->clearMask, work->clearColor[0][0],
	              work->clearColor[0][1], work->clearColor[0][2], work->clearColor[0][3]);
	if (work->hasViewport) {
		rw_dtrace_add(" viewport %.6g,%.6g %.6gx%.6g", work->viewport[0], work->viewport[1],
		              work->viewport[2], work->viewport[3]);
	} else {
		rw_dtrace_add(" viewport -");
	}
	if (work->hasScissor) {
		rw_dtrace_add(" scissor %u,%u %ux%u", work->scissor[0], work->scissor[1],
		              work->scissor[2], work->scissor[3]);
	} else {
		rw_dtrace_add(" scissor -");
	}
	rw_dtrace_add(" vertices %u x %u\n", work->vertexCount, work->instanceCount);
	rw_dtrace_add("  primitive %u start %u base vertex %d instance %u cull %u winding %u fill %u "
	              "depth %s%s blend%s\n",
	              work->primitive, work->vertexStart, work->baseVertex, work->baseInstance,
	              work->cullMode, work->winding, work->fillMode, work->depth != nil ? "yes" : "no",
	              work->depthStencilState != nil ? " with a state" : "",
	              ((DtvMetalRenderPipeline *)work->render)->_traceBlend);
	if (work->indexBuffer != nil) {
		rw_dtrace_indices(work);
	}
	for (unsigned i = 0; i < work->colorCount && i < 8; i++) {
		if (work->color[i] != nil) {
			rw_dtrace_target_note(work->color[i], colour[i], work->colorLevel[i],
			                      work->colorSlice[i]);
		}
	}
	for (unsigned i = 0; i < work->textureCount && i < RW_MAX_BUFFERS; i++) {
		id object = work->textures[i];
		struct rw_dtrace_image image;
		char at[80];
		char stats[448];

		if (object == nil) {
			continue;
		}
		rw_dtrace_at(at, sizeof(at), object);
		image = rw_dtrace_image_make((unsigned)[object width], (unsigned)[object height],
		                             (unsigned)[object pixelFormat]);
		if (image.texels != NULL) {
			(void)rw_dtrace_image_texture(&image, textures[i], 0, 0);
		}
		if (image.texels == NULL) {
			rw_dtrace_add("  src %u tex %s: %s\n", i, at,
			              image.why[0] != '\0' ? image.why : "not read");
			rw_ct_add(sig, sizeof(sig), &sig_at, "%ux%u f%u -|", (unsigned)[object width],
			          (unsigned)[object height], (unsigned)[object pixelFormat]);
			continue;
		}
		rw_ct_format_stats(&image.stats, stats, sizeof(stats));
		rw_dtrace_add("  src %u tex %s: %s\n", i, at, stats);
		rw_ct_add(sig, sizeof(sig), &sig_at, "%ux%u f%u %016llx|", (unsigned)[object width],
		          (unsigned)[object height], (unsigned)[object pixelFormat],
		          (unsigned long long)image.stats.hash);
		{
			char means[160];

			rw_ct_format_means(&image.stats, means, sizeof(means));
			rw_ct_add(brief, sizeof(brief), &brief_at, "%s%s %s",
			          brief_at != 0 ? ", " : "", at, means);
		}
		rw_dtrace_source_copy(object, i, k, &image);
		{
			const char *dumped = rw_dtrace_dump_image(&image, textures[i], 0, 0);

			if (dumped != NULL) {
				rw_dtrace_add("  dumped %s\n", dumped);
			}
		}
		free(image.texels);
	}
	for (unsigned i = 0; i < work->vertexBufferCount && i < 4; i++) {
		/* (level 2: the whole of a small path, which is what a draw of one goes wrong by) */
		char floats[2400];

		if (work->vertexBuffers[i] == nil) {
			continue;
		}
		rw_dtrace_floats(floats, sizeof(floats), work->vertexBuffers[i],
		                 work->vertexBufferOffsets[i], rw_dtrace_level() >= 2 ? 160 : 24);
		rw_dtrace_add("  vbuf %u +%zu: %s\n", i, work->vertexBufferOffsets[i], floats);
	}
	for (unsigned i = 0; i < work->count && i < 4; i++) {
		char floats[320];

		if (work->buffers[i] == nil) {
			continue;
		}
		rw_dtrace_floats(floats, sizeof(floats), work->buffers[i], work->bufferOffsets[i], 16);
		rw_dtrace_add("  fbuf %u +%zu: %s\n", i, work->bufferOffsets[i], floats);
	}
	rw_dtrace_flush();
	if (rw_ct_sigset_add(&seen, rw_ct_hash(sig, sig_at)) && rw_dtrace_room()) {
		char target[80];

		rw_dtrace_at(target, sizeof(target), work->colorCount > 0 ? work->color[0] : nil);
		rw_print("dtrace cb %u draw %u %s -> %s: %s\n", rw_dtrace_running->number, k, label,
		         target, brief[0] != '\0' ? brief : "no source read");
	}
}

/* A pass that only cleared: one line, since a wallpaper cleared to black and never drawn over is
 * a different failure from one drawn over in black. */
static void
rw_dtrace_clear(DtvMetalWork *work, struct rwa_texture *const *colour, unsigned k)
{
	char stamp[32];

	if (rw_dtrace_running == NULL) {
		return;
	}
	rw_dtrace_stamp(stamp, sizeof(stamp));
	rw_dtrace_text_reset();
	if (work->colorCount > 0) {
		char target[80];

		rw_dtrace_at(target, sizeof(target), work->color[0]);
		rw_dtrace_add("%s cb %u draw %u clear-only -> target %s level %u slice %u mask 0x%x "
		              "(%.6g %.6g %.6g %.6g)\n", stamp, rw_dtrace_running->number, k, target,
		              work->colorLevel[0], work->colorSlice[0], work->clearMask,
		              work->clearColor[0][0], work->clearColor[0][1], work->clearColor[0][2],
		              work->clearColor[0][3]);
	} else {
		rw_dtrace_add("%s cb %u draw %u clear-only -> no colour attachment\n", stamp,
		              rw_dtrace_running->number, k);
	}
	for (unsigned i = 0; i < work->colorCount && i < 8; i++) {
		if (work->color[i] != nil) {
			rw_dtrace_target_note(work->color[i], colour[i], work->colorLevel[i],
			                      work->colorSlice[i]);
		}
	}
	rw_dtrace_flush();
}

/* A blit: one line and nothing else. Its destination is not read after the buffer like a colour
 * target is: that would be a -mesaTexture taken at a moment of the trace's own, which is the one
 * thing a trace of the draws must not do -- a copy of a surface refreshed by the tracing would be
 * a copy the draw never took. */
static void
rw_dtrace_blit(DtvMetalWork *work, unsigned k)
{
	BOOL from_texture = [work->blitFrom respondsToSelector:@selector(pixelFormat)];
	BOOL to_texture = [work->blitTo respondsToSelector:@selector(pixelFormat)];
	char stamp[32];

	if (rw_dtrace_running == NULL) {
		return;
	}
	rw_dtrace_stamp(stamp, sizeof(stamp));
	rw_dtrace_text_reset();
	rw_dtrace_add("%s cb %u draw %u blit %u from %s %lux%lu level %u slice %u at %u,%u size "
	              "%ux%u to %s %lux%lu level %u slice %u at %u,%u\n", stamp,
	              rw_dtrace_running->number, k, work->blit, from_texture ? "texture" : "buffer",
	              from_texture ? (unsigned long)[work->blitFrom width] : 0ul,
	              from_texture ? (unsigned long)[work->blitFrom height] : 0ul, work->fromLevel,
	              work->fromSlice, work->fromOrigin[0], work->fromOrigin[1], work->blitSize[0],
	              work->blitSize[1], to_texture ? "texture" : "buffer",
	              to_texture ? (unsigned long)[work->blitTo width] : 0ul,
	              to_texture ? (unsigned long)[work->blitTo height] : 0ul, work->toLevel,
	              work->toSlice, work->toOrigin[0], work->toOrigin[1]);
	rw_dtrace_flush();
}

/* A draw that was not made: one line saying which and why, since a draw missing from a file
 * that is otherwise complete is worse than no file. */
static void
rw_dtrace_skipped(unsigned k, const char *why)
{
	char stamp[32];

	if (rw_dtrace_running == NULL) {
		return;
	}
	rw_dtrace_stamp(stamp, sizeof(stamp));
	rw_dtrace_text_reset();
	rw_dtrace_add("%s cb %u draw %u skipped: %s\n", stamp, rw_dtrace_running->number, k, why);
	rw_dtrace_flush();
}

static void
rw_dtrace_failed(unsigned k, DtvMetalWork *work, const char *why)
{
	char stamp[32];

	if (rw_dtrace_running == NULL) {
		return;
	}
	rw_dtrace_stamp(stamp, sizeof(stamp));
	rw_dtrace_text_reset();
	rw_dtrace_add("%s cb %u draw %u %s failed: %s\n", stamp, rw_dtrace_running->number, k,
	              work->render != nil ? ((DtvMetalRenderPipeline *)work->render)->_traceLabel : "-", why);
	rw_dtrace_flush();
}

/*
 * dtvmetal_dtrace=1 or 2, read once, with one line saying what is on and where the file is. The
 * key has to start the arguments or follow a space, as the other readers in this file have it,
 * and `dtvmetal_dtrace_dump=` cannot be mistaken for it: the character after this key is the
 * '=', and there it is the '_'.
 */
static int
rw_dtrace_level(void)
{
	static long level = -1;

	if (level < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;
		long value = 0;

		if (dtv_boot_args(args, &size) == 0 &&
		    (at = strstr(args, "dtvmetal_dtrace=")) != NULL && (at == args || at[-1] == ' ') &&
		    at[strlen("dtvmetal_dtrace=")] >= '0' && at[strlen("dtvmetal_dtrace=")] <= '9') {
			value = strtol(at + strlen("dtvmetal_dtrace="), NULL, 10);
		}
		if (value > 0 && rw_named_here("dtvmetal_dtrace_only=") == 0) {
			value = 0;   /* the programs to trace are named, and this is none of them */
		}
		level = value < 0 ? 0 : value > 2 ? 2 : value;
		if (level > 0) {
			(void)rw_dtrace_file();   /* opened here, or said once that it cannot be */
			rw_print("dtvmetal_dtrace=%ld: every draw of this process is traced to %s.log%s%s\n",
			         level, rw_dtrace_stem,
			         level >= 2 ? ", and each draw's target read after it (this splits the "
			                      "GPU's work and can change the picture)" : "",
			         rw_dtrace_dump() ? ", with an image of each new content beside it" : "");
			rw_dtrace_stale_timer();
		}
	}
	return (int)level;
}

/* dtvmetal_dtrace_dump=1: the images themselves, beside the lines. Off unless asked for, since
 * it writes up to 16 MiB a draw. */
static int
rw_dtrace_dump(void)
{
	static int enabled = -1;

	if (enabled < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		enabled = 0;
		if (dtv_boot_args(args, &size) == 0 &&
		    (at = strstr(args, "dtvmetal_dtrace_dump=")) != NULL &&
		    (at == args || at[-1] == ' ')) {
			long most = strtol(at + strlen("dtvmetal_dtrace_dump="), NULL, 10);

			enabled = most == 1 ? (int)RW_DTRACE_DUMPS : (int)MIN(MAX(most, 0L), 9999L);
		}
	}
	return enabled;
}

/*
 * Occlusion query spans of the running render pass (semantics after Project Malum 1e73950d, MIT).
 * Neighbouring draws of the same pass, buffer, offset and mode share one rwa_query; results are
 * waited for and written into visibilityResultBuffer when the pass ends, before any blit,
 * dispatch or next pass runs.
 */
struct rw_vis_span {
	struct rwa_query *query; /* NULL for a named place with no draw */
	size_t offset;
	unsigned mode;           /* 1 boolean, 2 counting */
	uint64_t samples;
};

struct rw_vis_pass {
	uint64_t pass_id;
	DtvMetalBuffer *buffer;
	BOOL accumulate;
	struct rw_vis_span *spans;
	unsigned count;
	unsigned cap;
	struct rw_vis_span inline_spans[8];
	struct rwa_query *active;
	size_t active_offset;
	unsigned active_mode;
};

static void
rw_vis_end_active(struct rw_vis_pass *vis)
{
	if (vis->active != NULL) {
		MESA_VOID(query_end, vis->active);
		vis->active = NULL;
		vis->active_offset = 0;
		vis->active_mode = 0;
	}
}

static BOOL
rw_vis_push(struct rw_vis_pass *vis, struct rwa_query *q, size_t offset, unsigned mode)
{
	if (vis->spans == NULL) {
		vis->spans = vis->inline_spans;
		vis->cap = 8;
	}
	if (vis->count == vis->cap) {
		unsigned ncap = vis->cap * 2;
		struct rw_vis_span *next;

		if (vis->spans == vis->inline_spans) {
			next = malloc(ncap * sizeof(*next));
			if (next != NULL) {
				memcpy(next, vis->inline_spans, vis->count * sizeof(*next));
			}
		} else {
			next = realloc(vis->spans, ncap * sizeof(*next));
		}
		if (next == NULL) {
			RW_ONCE("out of memory recording occlusion query results\n");
			return NO;
		}
		vis->spans = next;
		vis->cap = ncap;
	}
	vis->spans[vis->count++] = (struct rw_vis_span){
		.query = q,
		.offset = offset,
		.mode = mode,
		.samples = 0,
	};
	return YES;
}

static void
rw_vis_finish_pass(struct rw_vis_pass *vis)
{
	rw_vis_end_active(vis);
	for (unsigned i = 0; i < vis->count; i++) {
		if (vis->spans[i].query != NULL) {
			uint64_t s = 0;
			char qwhy[256] = { 0 };

			if (MESA(query_result, vis->spans[i].query, &s, qwhy, sizeof(qwhy)) != 0) {
				rw_print("occlusion query result failed: %s\n", qwhy);
				s = 0;
			}
			vis->spans[i].query = NULL;
			vis->spans[i].samples = s;
		}
	}
	if (vis->count > 0 && vis->buffer != nil) {
		struct rwa_buffer *mb = [vis->buffer mesaBuffer];
		uint8_t *base = (uint8_t *)[vis->buffer dtvContents];
		size_t bufLen = [vis->buffer length];

		if (mb != NULL && base != NULL) {
			/* Synchronize buffer access as rwa_buffer_fill does so GPU and CPU stay coherent. */
			[vis->buffer dtvWaitForGPU:YES];
			for (unsigned i = 0; i < vis->count; i++) {
				size_t off = vis->spans[i].offset;

				if (off % 8 != 0 || bufLen < 8 || off > bufLen - 8) {
					continue;
				}
				BOOL seen = NO;
				for (unsigned j = 0; j < i; j++) {
					if (vis->spans[j].offset == off) {
						seen = YES;
						break;
					}
				}
				uint64_t cur = 0;
				if (seen || vis->accumulate) {
					memcpy(&cur, base + off, sizeof(cur));
				}
				if (vis->spans[i].mode == 2) {
					cur += vis->spans[i].samples;
				} else if (vis->spans[i].samples != 0) {
					cur = vis->accumulate ? (cur | 1ull) : 1ull;
				}
				memcpy(base + off, &cur, sizeof(cur));
			}
		}
	}
	if (vis->spans != NULL && vis->spans != vis->inline_spans) {
		free(vis->spans);
	}
	vis->spans = NULL;
	vis->count = 0;
	vis->cap = 0;
	vis->pass_id = 0;
	vis->buffer = nil;
	vis->accumulate = NO;
}

- (void)dtvRunWork
{
	char why[512] = { 0 };
	uint64_t t_wait = mach_absolute_time();

	_fenced = rw_fence_mode([_queue device]) && _ran != nil;
	if (_fenced) {
		dispatch_semaphore_wait([_queue dtvFlights], DISPATCH_TIME_FOREVER);
		[self dtvWaitForWriteBacks];
	}
	/* dtvmetal_dtrace=N: this buffer's number and its colour targets, in a struct of this
	 * call's own -- a command buffer's whole run holds the context lock, so the one pointer to
	 * it that the draw and the clear paths share cannot be another buffer's. When the trace is
	 * off this is one compare per buffer. */
	struct rw_dtrace_cb traced = { 0 };
	int dtrace = rw_dtrace_level();

	rw_pipe_enter();
	if (dtrace != 0) {
		traced.number = rw_dtrace_cb_number();
		rw_dtrace_running = &traced;
	}
	rw_commit_epoch++;
	rw_this_run = rw_commit_epoch != 0 ? rw_commit_epoch : 1;
	/* the time from here on, and how long the lock kept this buffer waiting first (another
	 * thread's draw: the context is one, rw_pipe_lock) */
	uint64_t t0 = mach_absolute_time();
	unsigned draws = 0, dispatches = 0, blits = 0;
	/* dtvmetal_stats: the gap since the last run ended (the second line's "away") */
	if (rw_stats_period() != 0) {
		rw_stats_run_begin(t0);
	}
	for (DtvMetalWork *work in _work) {
		if (work->blit != 0) {
			blits++;
		} else if (work->render != nil) {
			draws++;
		} else if (!work->clearOnly && !work->visibilityOnly) {
			dispatches++;
		}
	}
	_status = RW_CB_COMMITTED;
	/* noted as the next work begins, since a work's own targets are not yet drawn while it takes its textures in */
	DtvMetalWork *before = nil;
	struct rw_vis_pass vis = { 0 };

	rw_run_written = [[NSMutableArray alloc] init];
	for (DtvMetalWork *work in _work) {
		if (before != nil) {
			rw_run_wrote(before);
		}
		before = work;
		if (vis.pass_id != 0 && work->visibilityPass != vis.pass_id) {
			rw_vis_finish_pass(&vis);
		}
		if (work->visibilityOnly) {
			rw_vis_end_active(&vis);
			if (work->visibilityBuffer != nil && work->visibilityMode != 0) {
				if (vis.pass_id == 0) {
					vis.pass_id = work->visibilityPass;
					vis.buffer = (DtvMetalBuffer *)work->visibilityBuffer;
					vis.accumulate = work->visibilityAccumulate;
				}
				(void)rw_vis_push(&vis, NULL, work->visibilityOffset, work->visibilityMode);
			}
			continue;
		}
		/* dtvmetal_stats: the start of this item in the run, for a draw's setup
		 * counter (stats.h) -- one clock read an item when the counters are on,
		 * one test of a static when they are off */
		uint64_t t_item = rw_stats_period() != 0 ? mach_absolute_time() : 0;

		if (work->blit != 0) {
			if (dtrace != 0) {
				rw_dtrace_blit(work, rw_dtrace_draw_number());
			}
			if (!rw_run_blit(work, why, sizeof(why))) {
				rw_print("a blit (kind %u) failed: %s\n", work->blit, why);
			}
			continue;
		}
		if (work->clearOnly) {
			struct rwa_texture *color[8] = { NULL };

			for (unsigned i = 0; i < work->colorCount && i < 8; i++) {
				color[i] = [work->color[i] mesaTexture];
			}
			if (dtrace != 0) {
				rw_dtrace_clear(work, color, rw_dtrace_draw_number());
			}
			if (mesa.clear_pass_levels != NULL) {
				if (MESA(clear_pass_levels, color, work->colorLevel, work->colorSlice, work->colorCount,
					 work->clearMask, work->clearColor, [work->depth mesaTexture],
					 work->clearsDepth ? &work->clearDepth : NULL,
					 work->clearsStencil ? &work->clearStencil : NULL, why, sizeof(why)) != 0) {
					rw_print("a pass's clear failed: %s\n", why);
				}
			} else if (mesa.clear_pass != NULL &&
			    MESA(clear_pass, color, work->colorCount, work->clearMask, work->clearColor,
					    [work->depth mesaTexture], work->clearsDepth ? &work->clearDepth : NULL,
					    work->clearsStencil ? &work->clearStencil : NULL, why, sizeof(why)) != 0) {
				rw_print("a pass's clear failed: %s\n", why);
			}
			continue;
		}
		if (work->render != nil) {
			if (work->visibilityMode != 0 && work->visibilityBuffer != nil) {
				BOOL share = vis.active != NULL &&
				    vis.pass_id == work->visibilityPass &&
				    vis.buffer == work->visibilityBuffer &&
				    vis.active_offset == work->visibilityOffset &&
				    vis.active_mode == work->visibilityMode;

				if (!share) {
					rw_vis_end_active(&vis);
					if (vis.pass_id == 0) {
						vis.pass_id = work->visibilityPass;
						vis.buffer = (DtvMetalBuffer *)work->visibilityBuffer;
						vis.accumulate = work->visibilityAccumulate;
					}
					char qwhy[256] = { 0 };
					struct rwa_query *q =
					    MESA(query_begin, [[_queue device] mesaDevice], qwhy, sizeof(qwhy));

					if (q == NULL) {
						rw_print("occlusion query begin failed: %s\n", qwhy);
					}
					if (rw_vis_push(&vis, q, work->visibilityOffset, work->visibilityMode)) {
						vis.active = q;
						vis.active_offset = work->visibilityOffset;
						vis.active_mode = work->visibilityMode;
					} else if (q != NULL) {
						MESA_VOID(query_end, q);
						(void)MESA(query_result, q, NULL, qwhy, sizeof(qwhy));
					}
				}
			} else if (vis.active != NULL) {
				rw_vis_end_active(&vis);
			}
			(void)[self runDraw:work why:why size:sizeof(why) itemStart:t_item];   /* (a draw that fails is said and skipped) */
			continue;
		}
		if (work->indirectBuffer != nil && !rw_resolve_indirect_dispatch(work)) {
			continue;
		}
		struct rwa_buffer *buffers[RW_MAX_BUFFERS] = { NULL };
		struct rwa_texture *textures[RW_MAX_BUFFERS] = { NULL };
		struct rwa_sampler *samplers[RW_MAX_BUFFERS] = { NULL };
		/* Metal's one [[buffer(n)]] table, passed BOTH ways: `buffers` is what is
		 * bound at each index, `table` is the same thing with Metal's own offset
		 * beside it, and the library takes from each side what that side owns -- an
		 * argument buffer's encoding offset and a buffer argument's own offset come
		 * from the table, and which an index is nobody but the shader knows. */
		struct rwa_buffer_bind table[RW_MAX_BUFFERS] = { { NULL, 0 } };

		for (unsigned i = 0; i < work->count; i++) {
			buffers[i] = [work->buffers[i] mesaBuffer];
			table[i].buffer = buffers[i];
			table[i].offset = work->bufferOffsets[i];
			if (buffers[i] == NULL && work->buffers[i] != nil) {
				rw_print("buffer %u of this dispatch did not come "
				         "from the compiler library, so it cannot be bound\n", i);
			}
		}
		for (unsigned i = 0; i < work->textureCount; i++) {
			textures[i] = [work->textures[i] mesaTexture];
		}
		for (unsigned i = 0; i < work->samplerCount; i++) {
			samplers[i] = [work->samplers[i] mesaSampler];
		}
		struct rwa_bindings bindings = {
			.buffers = buffers, .buffer_count = work->count,
			.textures = textures, .texture_count = work->textureCount,
			.samplers = samplers, .sampler_count = work->samplerCount,
		};

		/* rwa_dispatch_buffers when the library has it, which is the same call with
		 * Metal's offsets passed as well; a library too old to have it is used
		 * through rwa_dispatch, and then a kernel with a set is refused by name
		 * there and every offset is read as zero -- which is what an older library
		 * did with one in any case, out loud. */
		if (mesa.grid_threads != NULL) {
			MESA_VOID(grid_threads, [work->pipeline compute],
				  work->threads[0] != 0 ? work->threads : NULL);
		}
		if (mesa.threadgroup_memory_at != NULL) {
			for (unsigned k = 0; k < 32; k++) {
				MESA_VOID(threadgroup_memory_at, [work->pipeline compute], k,
					  work->threadgroupBytes[k]);
			}
		} else if (mesa.threadgroup_memory != NULL) {
			MESA_VOID(threadgroup_memory, [work->pipeline compute], work->threadgroupBytes[0]);
		}
		/* dtvmetal_ctrace=N: which dispatch this is, and what it is about to run on.
		 * With the boot argument absent rw_ctrace_max() answers 0 and this is one
		 * compare. */
		struct rw_ctrace traced = { 0 };
		unsigned ctrace = 0;

		if (rw_ctrace_max() > 0) {
			unsigned number = rw_ctrace_number();

			if (number <= rw_ctrace_max()) {
				ctrace = number;
				traced.k = number;
				rw_ctrace_before(work, &traced);
			}
		}
		uint64_t t_dispatch = ctrace != 0 ? mach_absolute_time() : 0;
		int rc = mesa.dispatch_buffers != NULL
			    ? MESA(dispatch_buffers, [work->pipeline compute], &bindings,
						    table, work->count, work->groups,
						    work->size, why, sizeof(why))
			    : MESA(dispatch, [work->pipeline compute], &bindings, work->groups,
					    work->size, why, sizeof(why));
		if (ctrace != 0) {
			if (rc == 0 && mesa.finish != NULL) {
				rc = MESA(finish, [[_queue device] mesaDevice], why, sizeof(why));
			}
			mach_timebase_info_data_t tb;

			mach_timebase_info(&tb);
			rw_ctrace_after(work, &traced, rc,
			                (mach_absolute_time() - t_dispatch) * tb.numer / tb.denom /
			                    1000ull);
		}
		if (rc != 0) {
			static unsigned said;

			/* the one dispatch is lost, not the rest of the frame (see -failWith:) */
			if (said++ < 64) {
				rw_print("the dispatch failed: %s\n", why);
			}
		}
	}
	if (before != nil) {
		rw_run_wrote(before);
	}
	if (vis.pass_id != 0) {
		rw_vis_finish_pass(&vis);
	}
	if (_fenced) {
		[self dtvLeaveToWaiter];
		goto done;
	}
	/* the draws of this command buffer, submitted together and waited for once (rwa_draw_wait(false)) */
	if (mesa.draw_wait != NULL && mesa.finish != NULL && [_work count] != 0) {
		/* dtvmetal_stats: the time inside this finish (stats.h) */
		uint64_t t_finish = rw_stats_period() != 0 ? mach_absolute_time() : 0;
		int finish_rc = MESA(finish, [[_queue device] mesaDevice], why, sizeof(why));

		if (t_finish != 0) {
			rw_stats_finish(&rw_counters, rw_stats_ns_since(t_finish));
		}
		if (finish_rc != 0) {
			rw_print("the command buffer's work did not finish: %s\n", why);
			_error = [[NSError errorWithDomain:@"DtvMetal" code:3
						  userInfo:@{ NSLocalizedDescriptionKey: [NSString stringWithUTF8String:why] }] retain];
			_status = RW_CB_ERROR;
			if (dtrace != 0) {
				char stamp[32];

				rw_dtrace_stamp(stamp, sizeof(stamp));
				rw_dtrace_text_reset();
				rw_dtrace_add("%s cb %u did not finish: %s\n", stamp, traced.number, why);
				rw_dtrace_flush();
				rw_dtrace_sync();
				rw_dtrace_running = NULL;
			}
			goto done;
		}
	}
	/*
	 * dtvmetal_dtrace: what each of the buffer's distinct colour targets holds, once its work
	 * has finished and BEFORE the copies are written back to their surfaces -- a target that is
	 * a copy of a surface is read as the copy, which is what the GPU wrote into it. One line per
	 * target, and the file is synced here: this is the end of the buffer's trace.
	 */
	if (dtrace != 0) {
		rw_dtrace_targets();
		rw_dtrace_sync();
	}
	/* the surfaces this buffer drew into through copies of them, written back (-writeBackToSurface):
	 * each texture ONCE, however many of the buffer's draws had it for a target. The GPU has finished
	 * them all by here, so a write-back for every draw copied the same 8 MB out again for each -- three
	 * draws into the screen, three copies (logs/uart_20261218-110212.log, +374.130). In the order of
	 * their last draws, so that of two textures over one surface the one drawn last still wins. */
	{
		NSArray *written = rw_run_written;
		bool drewIntoImport = false;

		if ([self dtvOrderCopiesOut:written] &&
		    MESA(finish, [[_queue device] mesaDevice], why, sizeof(why)) != 0) {
			for (DtvMetalTexture *texture in written) {
				[texture dtvCopyOutFailed:why];
			}
		}
		for (DtvMetalTexture *texture in written) {
			[texture writeBackToSurface];
			/* An imported surface needs no write-back -- the GPU drew into it
			 * itself -- but its seed must move once the pixels are complete, or
			 * dtvPresent() skips the frame (import.h's order). */
			if ([texture dtvFinishImportedSurface]) {
				drewIntoImport = true;
			}
		}
		if (drewIntoImport && rw_stats_period() != 0) {
			rw_stats_import_draw(&rw_counters);
		}
	}
	_status = RW_CB_SCHEDULED;   /* submitted; the fence below is what makes it completed */
done:
	rw_this_run = 0;
	[rw_run_written release];
	rw_run_written = nil;
	rw_destroy_left();
	/* the draw and clear paths reach the running buffer through this pointer: it is cleared on
	 * every way out of the run, an error's included */
	rw_dtrace_running = NULL;
	/* dtvmetal_stats: this run's end, for the next run's "away" (stats.h) -- written inside
	 * the context lock, which the next run takes before it reads the value */
	if (rw_stats_period() != 0) {
		rw_stats_run_end = mach_absolute_time();
	}
	rw_pipe_leave();
	rw_say_slow_buffer(draws, dispatches, blits, t_wait, t0, _committedAt, _committer);
	if (rw_stats_period() != 0) {
		rw_stats_end_run(draws, dispatches, blits, t0);
	}
	if (_fenced) {
		return;   /* the rest is -dtvEnd:'s */
	}
	[self dtvSurfacesDone];
	[self dtvRan];
	/* The queue's slot goes back here and on every way out of this method, a failed draw
	 * included: a buffer that errored is as finished as one that drew, and a slot kept
	 * because of an error would turn one bad draw into a queue that blocks for ever. */
	[self dtvReturnSlot];
	/* and only then the handlers, so that a handler which makes the next command buffer
	 * is not waiting for a slot this one still holds */
	[self dtvDeliverHandlers];
}

/* The textures a work of this run wrote that are written back: the list has each ONCE, in the order of their last
 * draws. */
static void
rw_run_wrote(DtvMetalWork *work)
{
	id targets[RW_MAX_BUFFERS] = { nil };
	unsigned count = [work dtvWrittenTextures:targets];

	for (unsigned i = 0; i < count; i++) {
		if ([targets[i] isKindOfClass:[DtvMetalTexture class]]) {
			DtvMetalTexture *t = [(DtvMetalTexture *)targets[i] dtvWriteBackTexture];

			[rw_run_written removeObjectIdenticalTo:t];
			[rw_run_written addObject:t];
		}
	}
}

/* dtvmetal_gpuout: the GPU ordered to write back the surfaces it can. Not one that two textures of this buffer are
 * over: the last has to win, and the processor writes in order. YES when there is a job to wait for. */
- (BOOL)dtvOrderCopiesOut:(NSArray *)written
{
	BOOL ordered = NO;

	if (rw_gpuout_mode() == 0) {
		return NO;
	}
	for (DtvMetalTexture *texture in written) {
		IOSurfaceRef surface = [texture dtvWrittenSurface];
		BOOL alone = surface != NULL && ![texture dtvSharedInThisRun];

		for (DtvMetalTexture *other in written) {
			alone = alone && (other == texture || [other dtvWrittenSurface] == NULL ||
			                  IOSurfaceGetID([other dtvWrittenSurface]) != IOSurfaceGetID(surface));
		}
		if (alone && [texture dtvOrderCopyOut]) {
			ordered = YES;
		}
	}
	return ordered;
}

/* dtvmetal_early: all this buffer leaves behind is in surfaces of the display, by copies the GPU has been ordered. */
- (BOOL)dtvMayLeaveEarly:(NSArray *)written
{
	BOOL shown = NO;

	for (DtvMetalTexture *texture in written) {
		struct rw_back back;

		if ([texture dtvBack:&back]) {
			if (![texture dtvMayLeaveEarly]) {
				return NO;
			}
			shown = YES;
		}
	}
	return shown;
}

/* dtvmetal_fence: the end of the run, with the context's lock: the work submitted, and what is left to do given to
 * the waiter's thread. */
- (void)dtvLeaveToWaiter
{
	NSArray *written = rw_run_written;
	NSString *failed = nil;
	struct rwa_fence *fence = NULL, *out = NULL;
	unsigned run = rw_this_run;
	BOOL noted = YES;
	char why[512] = { 0 };

	if ([_work count] != 0) {
		fence = MESA(flush_fence, [[_queue device] mesaDevice], why, sizeof(why));
		if (fence == NULL) {
			failed = [NSString stringWithUTF8String:why];
		}
	}
	/* (a fence of their own: a copy that fails is not the drawing's failure) */
	if (failed == nil && [self dtvOrderCopiesOut:written]) {
		out = MESA(flush_fence, [[_queue device] mesaDevice], why, sizeof(why));
		if (out == NULL) {
			for (DtvMetalTexture *texture in written) {
				[texture dtvCopyOutFailed:why];
			}
		}
	}
	for (DtvMetalTexture *texture in written) {
		struct rw_back back;

		if ([texture dtvBack:&back]) {
			[texture dtvTakeReading];
			noted = rw_back_add(back) && noted;
		}
	}
	if (_left != nil && failed == nil && out != NULL && [self dtvMayLeaveEarly:written]) {
		RW_ONCE("dtvmetal_early: the first frame of the screen leaves before it is drawn\n");
		for (DtvMetalTexture *texture in written) {
			if ([texture dtvWrittenSurface] != NULL) {
				[texture dtvLeavesEarly];
			}
		}
		[self dtvLeave];
	}
	/* the block retains this buffer and the textures until the end */
	dispatch_async(rw_waiter_queue(), ^{
		static BOOL named;

		if (!named) {
			named = YES;
			(void)pthread_setname_np("dtvmetal.waiter");
		}
		rw_on_submission_thread = YES;
		[self dtvEnd:fence copies:out failed:failed written:written run:run];
		rw_on_submission_thread = NO;
	});
	if (!noted) {
		/* no memory to say what is to come: it is waited for here, the lock given back meanwhile */
		rw_pipe_leave();
		dispatch_sync(rw_waiter_queue(), ^{ });
		rw_pipe_enter();
	}
}

/* dtvmetal_fence, on the waiter's thread: what the run does itself without it. */
- (void)dtvEnd:(struct rwa_fence *)fence
	copies:(struct rwa_fence *)out
	failed:(NSString *)failed
       written:(NSArray *)written
	   run:(unsigned)run
{
	BOOL copied = NO;

	if (fence != NULL) {
		char why[512] = { 0 };
		uint64_t t_finish = rw_stats_period() != 0 ? mach_absolute_time() : 0;

		if (mesa.fence_wait(fence, why, sizeof(why)) != 0) {
			failed = [NSString stringWithUTF8String:why];
		}
		mesa.fence_destroy(fence);
		if (t_finish != 0) {
			rw_stats_finish(&rw_counters, rw_stats_ns_since(t_finish));
		}
	}
	if (out != NULL) {
		char why[512] = { 0 };

		copied = mesa.fence_wait(out, why, sizeof(why)) == 0;
		if (!copied && failed == nil) {
			for (DtvMetalTexture *texture in written) {
				[texture dtvCopyOutFailed:why];
			}
		}
		mesa.fence_destroy(out);
	}
	if (failed != nil) {
		rw_print("the command buffer's work did not finish: %s\n", [failed UTF8String]);
		_error = [[NSError errorWithDomain:@"DtvMetal" code:3
					  userInfo:@{ NSLocalizedDescriptionKey: failed }] retain];
	}
	bool drewIntoImport = false;

	for (DtvMetalTexture *texture in written) {
		struct rw_back back;

		if (failed == nil) {
			rw_this_run = run;   /* (what a texture over a buffer has looked at: follow.h) */
			[texture writeBackToSurface];
			rw_this_run = 0;
			drewIntoImport = [texture dtvFinishImportedSurface] || drewIntoImport;
		} else if (copied) {
			(void)[texture dtvCopyOutDone];   /* (the GPU has written the surface all the same) */
		}
		if ([texture dtvBack:&back]) {
			[texture dtvDropReading];
			[texture dtvForgetCopyOut];
			rw_back_done(back);
		}
	}
	if (drewIntoImport && rw_stats_period() != 0) {
		rw_stats_import_draw(&rw_counters);
	}
	[self dtvSurfacesDone];
	/* scheduled and completed at once; a handler added from here on is delivered at once */
	_status = failed != nil ? RW_CB_ERROR : RW_CB_COMPLETED;
	[self dtvRan];
	[self dtvReturnSlot];
	dispatch_semaphore_signal([_queue dtvFlights]);
	[self dtvDeliverHandlers];
}

/* A draw, built out of what the encoder recorded. Separate from the dispatch loop because the
 * two have different bindings -- a draw has them per stage -- and folding them together would
 * mean a struct whose fields mean different things depending on a flag. */
/*
 * Boot-arg dtvmetal_bisect=S (seconds of uptime): from then on, for RW_BISECT_PHASE seconds each, the draws of one group
 * of render pipelines after another (RW_BISECT_GROUPS groups, by a hash of the pipeline's label, each named once in
 * the log) are skipped -- with a screen recording (rec_secs) the phase in which something black goes away names the
 * group, and the log names its pipelines. Then everything is drawn again.
 */
/*
 * The arguments of an indirect draw or dispatch, out of the buffer the application named, at the
 * moment the work runs: Metal's MTLDrawPrimitivesIndirectArguments (vertexCount, instanceCount,
 * vertexStart, baseInstance), MTLDrawIndexedPrimitivesIndirectArguments (indexCount,
 * instanceCount, indexStart, baseVertex, baseInstance) and MTLDispatchThreadgroupsIndirectArguments
 * (threadgroupsPerGrid), all 32-bit words. The buffer is shared memory, so the processor reads
 * what the GPU wrote once the work before that writes it has been waited for. NO, said, for arguments that do not fit the buffer.
 */
static const uint32_t *
rw_indirect_words(DtvMetalWork *work, unsigned words)
{
	if ([work->indirectBuffer isKindOfClass:[DtvMetalBuffer class]]) {
		[(DtvMetalBuffer *)work->indirectBuffer dtvLookAtCaller];
	}
	rw_wait_to_read(work->indirectBuffer);
	const uint8_t *bytes = [work->indirectBuffer contents];
	NSUInteger length = [work->indirectBuffer length];

	if (bytes == NULL || work->indirectOffset % 4 != 0 ||
	    work->indirectOffset + 4 * (size_t)words > length) {
		rw_print("the arguments of an indirect %s are %u words at byte %zu of a buffer of %lu "
		         "bytes%s, and are not read\n", work->render != nil ? "draw" : "dispatch", words,
		         work->indirectOffset, (unsigned long)length,
		         bytes == NULL ? " the processor cannot read" : "");
		return NULL;
	}
	return (const uint32_t *)(bytes + work->indirectOffset);
}

static BOOL
rw_resolve_indirect_draw(DtvMetalWork *work)
{
	const uint32_t *w = rw_indirect_words(work, work->indexBuffer != nil ? 5 : 4);

	if (w == NULL) {
		return NO;
	}
	if (work->indexBuffer == nil) {
		work->vertexCount = w[0];
		work->instanceCount = w[1];
		work->vertexStart = w[2];
		work->baseInstance = w[3];
	} else {
		work->vertexCount = w[0];
		work->instanceCount = w[1];
		/* the first index is an offset into the index buffer, in indices */
		work->indexBufferOffset += (size_t)w[2] * (work->indexType == 1 ? 4 : 2);
		work->baseVertex = (int32_t)w[3];
		work->baseInstance = w[4];
	}
	return work->vertexCount != 0 && work->instanceCount != 0;
}

static BOOL
rw_resolve_indirect_dispatch(DtvMetalWork *work)
{
	const uint32_t *w = rw_indirect_words(work, 3);

	if (w == NULL) {
		return NO;
	}
	work->groups[0] = w[0];
	work->groups[1] = w[1];
	work->groups[2] = w[2];
	/* an empty grid is a dispatch of nothing, which Metal runs as nothing */
	return w[0] != 0 && w[1] != 0 && w[2] != 0;
}

static uint64_t
rw_bisect_start(void)
{
	static int known;
	static uint64_t start;

	if (!known) {
		char args[1024] = { 0 }, *at;
		size_t size = sizeof(args) - 1;

		known = 1;
		if (dtv_boot_args(args, &size) == 0 && (at = strstr(args, "dtvmetal_bisect=")) != NULL) {
			start = strtoull(at + strlen("dtvmetal_bisect="), NULL, 10);
		}
	}
	return start;
}

static int
rw_bisect_skipped_group(void)
{
	static mach_timebase_info_data_t tb;
	static int said = -1;
	uint64_t start = rw_bisect_start(), up;
	int phase;

	if (start == 0) {
		return -1;
	}
	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	up = mach_absolute_time() * tb.numer / tb.denom / 1000000000ull;
	if (up < start) {
		return -1;
	}
	phase = (int)((up - start) / RW_BISECT_PHASE);
	if (phase >= rw_bisect_phases()) {
		phase = -1;
	}
	if (phase != said) {
		said = phase;
		rw_print("bisect: at %llu s of uptime, %s%d\n", up, phase < 0 ? "every group drawn again" : "skipping group ",
		         phase < 0 ? 0 : phase);
	}
	return phase;
}

- (BOOL)runDraw:(DtvMetalWork *)work why:(char *)why size:(size_t)size itemStart:(uint64_t)t_item
{
	/* t_item is the start of this draw's item in the run (-dtvRunWork), for the setup
	 * counter of dtvmetal_stats (stats.h); 0 when the counters are off */
	/* dtvmetal_dtrace=N: one compare when the trace is off, and the draw's own number in the
	 * process's sequence -- taken before anything can skip the draw, so that a file says that
	 * a draw was skipped rather than being short of it. */
	int dtrace = rw_dtrace_level();
	unsigned k = dtrace != 0 ? rw_dtrace_draw_number() : 0;

	if (work->indirectBuffer != nil && !rw_resolve_indirect_draw(work)) {
		if (dtrace != 0) {
			rw_dtrace_skipped(k, "an indirect draw whose arguments read nothing");
		}
		return YES;
	}
	struct rwa_texture *color[8] = { NULL };
	struct rwa_buffer *vertex_buffers[RW_MAX_BUFFERS] = { NULL };
	struct rwa_vertex_stream vertex_streams[RW_MAX_BUFFERS] = { { NULL, 0 } };
	struct rwa_buffer *fragment_buffers[RW_MAX_BUFFERS] = { NULL };
	struct rwa_texture *fragment_textures[RW_MAX_BUFFERS] = { NULL };
	struct rwa_sampler *fragment_samplers[RW_MAX_BUFFERS] = { NULL };
	/* and Metal's own table for each stage: the same entries as the arrays above with
	 * the OFFSET beside each, which rwa_bindings has nowhere to put. One array for
	 * both of the things an offset means -- which encoding of an argument buffer, and
	 * which block of a buffer argument -- because Metal has one call behind both. */
	struct rwa_buffer_bind vertex_table[RW_MAX_BUFFERS] = { { NULL, 0 } };
	struct rwa_buffer_bind fragment_table[RW_MAX_BUFFERS] = { { NULL, 0 } };

	{
		int skipped = rw_bisect_skipped_group();

		if (skipped >= 0 && work->render != nil && ((DtvMetalRenderPipeline *)work->render)->_bisectGroup == (unsigned)skipped) {
			if (dtrace != 0) {
				rw_dtrace_skipped(k, "dtvmetal_bisect skips this pipeline's group");
			}
			return YES;
		}
	}
	/* boot-arg dtvmetal_skip=a,b:N: the draws of every pipeline whose "vertex/fragment" function names contain
	 * one of these (with ":N", only its draws of more than N vertices) are not made (run glass29: skipping
	 * uber_vertex's draws of more than 4 vertices -- RenderBox's paths -- is what kept the GPU going).
	 * boot-arg dtvmetal_tiny=...: the same choice of draws, made with a 1x1 scissor -- every vertex shaded,
	 * next to no fragments -- which says whether the vertex or the fragment stage stops the GPU. */
	BOOL tiny = NO;
	if (work->render != nil) {
		const char *names = ((DtvMetalRenderPipeline *)work->render)->_names;
		if (rw_draw_chosen("dtvmetal_skip=", names, work->vertexCount)) {
			if (dtrace != 0) {
				rw_dtrace_skipped(k, "dtvmetal_skip names this pipeline");
			}
			return YES;
		}
		tiny = rw_draw_chosen("dtvmetal_tiny=", names, work->vertexCount);
	}
	if (mesa.render_draw == NULL) {
		snprintf(why, size, "this compiler library can compute but not yet draw");
		if (dtrace != 0) {
			rw_dtrace_failed(k, work, why);
		}
		[self failWith:why];
		return NO;
	}
	for (unsigned i = 0; i < work->colorCount; i++) {
		color[i] = [work->color[i] mesaTexture];
	}
	/*
	 * Metal's one vertex buffer table, split in two by the pipeline's own mask: an index
	 * the vertex descriptor fetches attributes from is a STREAM, with its offset, and
	 * every other index is a [[buffer(n)]] ARGUMENT of the vertex stage. The library
	 * refuses a descriptor that claims an index the module also reads as a buffer
	 * (air_metal.h), so the two sets cannot overlap and this split cannot drop a
	 * binding.
	 *
	 * The offset is honoured on the stream side and still unimplemented on the argument
	 * side, and that asymmetry is said out loud rather than left in a comment: the
	 * library takes a stream's offset as Metal's own `offset:` and rwa_bindings has
	 * nowhere to put one.
	 */
	unsigned stream_mask = [work->render vertexStreamMask];

	for (unsigned i = 0; i < work->vertexBufferCount; i++) {
		/* Metal's own offset, for whichever of the other two things index i is: an
		 * argument buffer (which encoding to read) or a buffer argument (which
		 * block). The library takes it from here and judges it there, where the
		 * shader's own address space is in hand; a stream's offset is the stream
		 * array's below and an index is never both. */
		if (!(stream_mask & (1u << i))) {
			vertex_table[i].buffer = [work->vertexBuffers[i] mesaBuffer];
			vertex_table[i].offset = work->vertexBufferOffsets[i];
		}
		if (i < RWA_MAX_VERTEX_BUFFERS && (stream_mask & (1u << i))) {
			vertex_streams[i].buffer = [work->vertexBuffers[i] mesaBuffer];
			vertex_streams[i].offset = work->vertexBufferOffsets[i];
			if (work->vertexBuffers[i] != nil &&
			    vertex_streams[i].buffer == NULL) {
				snprintf(why, size, "the buffer bound as vertex stream %u did "
						    "not come from the compiler library, so "
						    "there is nothing to fetch vertices out "
						    "of", i);
				if (dtrace != 0) {
					rw_dtrace_failed(k, work, why);
				}
				[self failWith:why];
				return NO;
			}
			continue;
		}
		vertex_buffers[i] = [work->vertexBuffers[i] mesaBuffer];
	}
	if ([work->render vertexStreamCount] > RW_MAX_BUFFERS) {
		snprintf(why, size, "this pipeline fetches from %u vertex stream slots and "
				    "this driver's table holds %u", [work->render
				    vertexStreamCount], RW_MAX_BUFFERS);
		if (dtrace != 0) {
			rw_dtrace_failed(k, work, why);
		}
		[self failWith:why];
		return NO;
	}
	for (unsigned i = 0; i < work->count; i++) {
		fragment_buffers[i] = [work->buffers[i] mesaBuffer];
		fragment_table[i].buffer = fragment_buffers[i];
		fragment_table[i].offset = work->bufferOffsets[i];
		if (work->buffers[i] != nil && fragment_buffers[i] == NULL) {
			snprintf(why, size, "the buffer bound at fragment buffer index %u did "
					    "not come from the compiler library, so there is "
					    "nothing to bind", i);
			if (dtrace != 0) {
				rw_dtrace_failed(k, work, why);
			}
			[self failWith:why];
			return NO;
		}
	}
	for (unsigned i = 0; i < work->textureCount; i++) {
		fragment_textures[i] = [work->textures[i] mesaTexture];
	}
	for (unsigned i = 0; i < work->samplerCount; i++) {
		fragment_samplers[i] = work->samplerClamped[i] &&
		    [work->samplers[i] respondsToSelector:@selector(mesaSamplerWithLodMin:max:)]
		    ? [work->samplers[i] mesaSamplerWithLodMin:work->samplerLod[i][0] max:work->samplerLod[i][1]]
		    : [work->samplers[i] mesaSampler];
	}
	struct rwa_draw draw = {
		.color = color,
		.color_count = work->colorCount,
		.color_level = work->colorLevel,
		.color_layer = work->colorSlice,
		.clear_colors = work->clearColor,
		.clear_mask = work->clearMask,
		/* The depth attachment, its two load actions, the state that was bound and
		 * the depth range of the viewport -- which is where the quad's own depth
		 * comes from, the generated vertex stage putting every corner at clip z = 0
		 * (-setViewport: has the whole of it). Without a viewport the contract's
		 * default [0, 1] applies and the quad sits at 0, the near plane. */
		.depth = [work->depth mesaTexture],
		.clear_depth = work->clearsDepth ? &work->clearDepth : NULL,
		.clear_stencil = work->clearsStencil ? &work->clearStencil : NULL,
		.depth_stencil = [work->depthStencilState mesaDepthStencil],
		.stencil_reference = { work->stencilReference[0], work->stencilReference[1] },
		.depth_range = work->hasDepthRange ? work->depthRange : NULL,
		.viewport = work->hasViewport ? work->viewport : NULL,
		.scissor = tiny ? (const unsigned[4]){ 0, 0, 1, 1 } : work->hasScissor ? work->scissor : NULL,
		.vertex = { .buffers = vertex_buffers, .buffer_count = work->vertexBufferCount },
		/* and the streams the layout fetches from, at Metal's own indices with
		 * Metal's own offsets; the count is what the library needs covered, which
		 * is the highest index the pipeline fetches from plus one. */
		.vertex_streams = vertex_streams,
		.vertex_stream_count = [work->render vertexStreamCount],
		.fragment = {
			.buffers = fragment_buffers, .buffer_count = work->count,
			.textures = fragment_textures, .texture_count = work->textureCount,
			.samplers = fragment_samplers, .sampler_count = work->samplerCount,
		},
		.primitive = work->primitive,
		.vertex_start = work->vertexStart,
		.vertex_count = work->vertexCount,
		/* The index buffer, by the same rule as every other resource here: it has to
		 * be one of ours, because what the library needs is the Gallium resource
		 * behind it and a buffer from the kernel path (or from another driver) has
		 * none. -mesaBuffer is nil for such a buffer, and nil here would be a draw
		 * the library reads as non-indexed -- the vertices in the wrong order, which
		 * is the one outcome worse than an error. So it is caught where the mapping
		 * fails and not left to the library, which has no way to tell the two apart. */
		.index_buffer = [work->indexBuffer mesaBuffer],
		.index_type = work->indexType,
		.index_buffer_offset = work->indexBufferOffset,
		.base_vertex = work->baseVertex,
		.instance_count = work->instanceCount,
		.base_instance = work->baseInstance,
		/* Metal's own table for each stage, at Metal's own indices: the offsets the
		 * arrays above have nowhere to put. The library takes an argument buffer's
		 * whole binding from here and a buffer argument's offset only, so the two
		 * readings cannot disagree -- and where both name a buffer it checks that
		 * they name the same one. */
		.vertex_buffer_table = vertex_table,
		.vertex_buffer_table_count = work->vertexBufferCount,
		.fragment_buffer_table = fragment_table,
		.fragment_buffer_table_count = work->count,
		.blend_color = { work->blendColor[0], work->blendColor[1], work->blendColor[2], work->blendColor[3] },
		.cull_mode = work->cullMode,
		.winding = work->winding,
		.fill_mode = work->fillMode,
		.depth_clamp = work->depthClamp,
		.opengl_clip = work->openGLClip,
		.depth_bias = work->depthBias[0],
		.depth_slope_scale = work->depthBias[1],
		.depth_bias_clamp = work->depthBias[2],
	};

	if (work->indexBuffer != nil && draw.index_buffer == NULL) {
		snprintf(why, size, "the index buffer of this draw did not come from the "
		         "compiler library, so there is nothing to read the indices out of");
		if (dtrace != 0) {
			rw_dtrace_failed(k, work, why);
		}
		[self failWith:why];
		return NO;
	}

	/* boot-arg dtvmetal_sync=1: each draw said before it goes and waited for after, so that the
	 * draw a GPU hang starts at is the last one said (run glass23/24: the GPU stopped once
	 * RenderBox's uber_fragment drew, with nothing to say which draw) */
	static int sync = -1;
	if (sync < 0) {
		char args[1024] = "";
		size_t sz = sizeof(args) - 1;
		sync = dtv_boot_args(args, &sz) == 0 && strstr(args, "dtvmetal_sync=1") != NULL;
	}
	if (sync) {
		rw_print("sync draw %s (%s): %u colours (formats %lu %lu %lu, the first %lux%lu), %u vertices "
		         "x %u, clears 0x%x (%.2f %.2f %.2f %.2f), viewport %s%.0f,%.0f %.0fx%.0f, scissor %s%u,%u %ux%u, "
		         "depth %s%s\n",
		         work->render != nil ? ((DtvMetalRenderPipeline *)work->render)->_traceLabel : "?",
		         work->render != nil ? ((DtvMetalRenderPipeline *)work->render)->_names : "-", work->colorCount,
		         work->colorCount > 0 ? (unsigned long)[work->color[0] pixelFormat] : 0ul,
		         work->colorCount > 1 ? (unsigned long)[work->color[1] pixelFormat] : 0ul,
		         work->colorCount > 2 ? (unsigned long)[work->color[2] pixelFormat] : 0ul,
		         work->colorCount > 0 ? (unsigned long)[work->color[0] width] : 0ul,
		         work->colorCount > 0 ? (unsigned long)[work->color[0] height] : 0ul,
		         work->vertexCount, work->instanceCount, work->clearMask, work->clearColor[0][0],
		         work->clearColor[0][1], work->clearColor[0][2], work->clearColor[0][3],
		         work->hasViewport ? "" : "(none) ", work->viewport[0], work->viewport[1], work->viewport[2],
		         work->viewport[3], work->hasScissor ? "" : "(none) ", work->scissor[0], work->scissor[1],
		         work->scissor[2], work->scissor[3], work->depth != nil ? "yes" : "no",
		         work->depthStencilState != nil ? " with a state" : "");
	}
	if (dtrace != 0) {
		/* the draw's block of the file, and one console line if its signature is new: the
		 * sources are the textures this draw itself bound above, which -mesaTexture has
		 * already refreshed, so nothing here takes a copy at a moment of its own */
		rw_dtrace_draw(work, color, fragment_textures, k);
	}
	/* dtvmetal_stats: setup is this item's work in the plug-in up to the call, draw is the
	 * time inside it (stats.h) -- both nothing when the counters are off, and a draw that
	 * returned before the call (skipped, refused) counts in neither */
	uint64_t t_call = t_item != 0 ? mach_absolute_time() : 0;

	if (t_call != 0) {
		rw_stats_setup(&rw_counters, rw_stats_ns_between(t_item, t_call));
	}
	int draw_rc = MESA(render_draw, [work->render render], &draw, why, size);
	if (t_call != 0) {
		rw_stats_draw(&rw_counters, rw_stats_ns_since(t_call));
	}
	if (draw_rc != 0) {
		if (dtrace != 0) {
			rw_dtrace_failed(k, work, why);
		}
		rw_say_unbound(work, why);
		[self failWith:why];
		return NO;
	}
	if (dtrace >= 2) {
		/* dtvmetal_dtrace=2: what the target holds after THIS draw, which needs this draw
		 * finished first. A finish here splits the work the library submitted together (one
		 * rwa_draw_wait per command buffer), so level 2 can change the picture: level 1 is
		 * what two boots are compared at. */
		char finish_why[512] = "";

		if (mesa.finish == NULL ||
		    MESA(finish, [[_queue device] mesaDevice], finish_why, sizeof(finish_why)) != 0) {
			rw_print("dtrace: a draw's target is not read after it: the draw did not "
			         "finish: %s\n", finish_why[0] != '\0' ? finish_why : "no finish here");
		} else {
			rw_dtrace_after_draw(work, color, k);
		}
	}
	if (sync && mesa.finish != NULL && MESA(finish, [[_queue device] mesaDevice], why, size) != 0) {
		rw_print("sync: the draw did not finish: %s\n", why);
	}
	if (sync) {
		rw_say_sync_inputs(work);
	}
	return YES;
}

/*
 * dtvmetal_sync=1, for the first draws into a screen-sized attachment: the first words of the buffers
 * each stage was given and, the draw finished, the pixel at the middle of where it may land. A frame
 * that comes out all zero is a vertex stage that put everything nowhere, a fragment stage that
 * wrote zero or a target nothing reached, and these numbers tell which.
 */
static void
rw_say_sync_inputs(DtvMetalWork *work)
{
	static unsigned said;

	if (work->colorCount == 0 || [work->color[0] width] < 1000 || said >= 16) {
		return;
	}
	said++;
	for (int stage = 0; stage < 2; stage++) {
		unsigned n = stage == 0 ? work->vertexBufferCount : work->count;

		for (unsigned i = 0; i < n && i < 6; i++) {
			id b = stage == 0 ? work->vertexBuffers[i] : work->buffers[i];
			size_t off = stage == 0 ? work->vertexBufferOffsets[i] : work->bufferOffsets[i];
			const float *f;

			rw_wait_to_read(b);
			if (b == nil || ![b respondsToSelector:@selector(contents)] ||
			    (f = (const float *)((const uint8_t *)[b contents] + off)) == NULL ||
			    [b length] < off + 32) {
				continue;
			}
			rw_print("sync   %s buffer %u (%lu bytes at %zu): %g %g %g %g %g %g %g %g\n",
			         stage == 0 ? "vertex" : "fragment", i, (unsigned long)[b length], off,
			         f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]);
		}
	}
	unsigned x = work->hasScissor ? work->scissor[0] + work->scissor[2] / 2 : (unsigned)[work->color[0] width] / 2;
	unsigned y = work->hasScissor ? work->scissor[1] + work->scissor[3] / 2 : (unsigned)[work->color[0] height] / 2;
	uint8_t px[16] = { 0 };

	if ([work->color[0] respondsToSelector:@selector(getBytes:bytesPerRow:fromRegion:mipmapLevel:)]) {
		[work->color[0] getBytes:px bytesPerRow:16 fromRegion:MTLRegionMake2D(x, y, 1, 1)
			     mipmapLevel:work->colorLevel[0]];
	}
	unsigned long long samples = mesa.probe_samples != NULL ? (unsigned long long)mesa.probe_samples() : ~0ull;
	unsigned long long prims = mesa.probe_prims != NULL ? (unsigned long long)mesa.probe_prims() : ~0ull;
	rw_print("sync   after it, attachment 0 at %u,%u: %02x %02x %02x %02x; samples passed: %lld; primitives "
	         "generated: %lld\n", x, y, px[0], px[1], px[2], px[3], samples == ~0ull ? -1ll : (long long)samples,
	         prims == ~0ull ? -1ll : (long long)prims);
}

/*
 * One draw that could not be made: said (the first few of each run), and only that draw is lost. It used to put the
 * whole command buffer in error and end it there: every draw after it in the frame was dropped, and the window server,
 * told the frame had failed, did not show it -- black blocks and whole black frames that came and went.
 */
- (void)failWith:(const char *)reason
{
	static unsigned said;

	if (said++ < 64) {
		rw_print("a draw is skipped: %s\n", reason);
	}
}

/* The fence is the whole point: a dispatch that the GPU does not finish must not read as a
 * result. air_run learned that the expensive way (docs/air.md section 5). */
- (void)waitUntilCompleted
{
	char who[96];

	RW_ONCE("the first -waitUntilCompleted comes from %s\n", rw_thread_say(who, sizeof(who)));
	[self dtvWaitRan:"waitUntilCompleted"];
	[self dtvFence];
}

/* The fence itself: the context finished, and the status completed only then. Called by
 * -waitUntilCompleted and by the run's own handler delivery (dtvDeliverHandlers). */
- (void)dtvFence
{
	char why[512] = { 0 };

	if (_status == RW_CB_ERROR || _fenced) {   /* (fenced: the waiter has said how it ended) */
		return;
	}
	rw_pipe_enter();
	int unfinished = MESA(finish, [[_queue device] mesaDevice], why, sizeof(why));
	rw_pipe_leave();
	if (unfinished != 0) {
		rw_print("THE GPU DID NOT FINISH: %s\n", why);
		_error = [[NSError errorWithDomain:@"DtvMetal" code:3
					  userInfo:@{ NSLocalizedDescriptionKey:
						      [NSString stringWithUTF8String:why] }] retain];
		_status = RW_CB_ERROR;
		return;
	}
	_status = RW_CB_COMPLETED;   /* the fence has been paid, and only now */
}

/* Q183: whether and where CoreAnimation waits for a buffer to be scheduled is what decides between
 * dtvmetal_async=1 and 2 (rw_async_mode), hence the line, in every mode. */
- (void)waitUntilScheduled
{
	char who[96];

	RW_ONCE("the first -waitUntilScheduled comes from %s\n", rw_thread_say(who, sizeof(who)));
	__atomic_store_n(&rw_waits_scheduled, YES, __ATOMIC_RELAXED);
	if (rw_async_mode() >= 2 || rw_fence_mode([_queue device]) ||
	    __atomic_load_n(&_held, __ATOMIC_ACQUIRE)) {
		[self dtvWaitRan:"waitUntilScheduled"];
	}
}

/*
 * HANDLERS, AND WHERE THEY RUN.
 *
 * Both of these used to call the block the moment it was added -- which is before the work
 * the block is about, on whichever thread encoded it. That was defensible while the only
 * caller was this port's own test; it is not once backboardd is the caller, and it is the
 * other half of why the system sends -[MTLCommandQueueSPI setCompletionQueue:]: a daemon
 * says WHERE its completion handlers may run precisely because it must not have them on its
 * own thread.
 *
 * So handlers are kept and delivered where the work happens: -commit. A scheduled handler
 * is delivered as soon as the recorded work has been submitted, a completed handler after
 * the GPU fence has been paid for -- the fence is only taken when somebody is actually
 * waiting on one, because this driver's -commit is otherwise asynchronous and a fence
 * nobody asked for would cost every frame. A handler added after the fact is delivered at
 * once rather than dropped: Metal calls that undefined, and losing it would be the kind of
 * silence this driver is trying to stop having.
 */
- (void)dtvDeliver:(void (^)(id))handler
{
	dispatch_queue_t queue = [_queue dtvCompletionQueue];

	if (queue != nil) {
		/* dispatch_async copies the block, which retains both this buffer and the
		 * handler it carries, so the buffer outlives its own completion. */
		dispatch_async(queue, ^{ handler(self); });
		return;
	}
	if (_ran != nil && rw_async_mode() != 0) {
		/* dtvmetal_async: never on the submission thread, where a handler that waits on a later
		 * buffer would wait for ever; in order, on a serial queue of this driver's */
		dispatch_async(rw_handler_queue(), ^{ handler(self); });
		return;
	}
	handler(self);
}

/* The handler kept for the run, or NO when the work it is about has already run -- scheduled or
 * further, an error included (3, 4, 5) -- and it is to be delivered now. */
- (BOOL)dtvKeepLocked:(void (^)(id))handler completed:(BOOL)completed
{
	NSMutableArray **list = completed ? &_completed : &_scheduled;

	if (_status >= RW_CB_SCHEDULED) {
		return NO;
	}
	if (*list == nil) {
		*list = [[NSMutableArray alloc] init];
	}
	id copied = [handler copy];

	[*list addObject:copied];
	[copied release];
	return YES;
}

- (BOOL)dtvKeep:(void (^)(id))handler completed:(BOOL)completed
{
	BOOL kept;

	pthread_mutex_lock(&_handlerLock);
	kept = [self dtvKeepLocked:handler completed:completed];
	pthread_mutex_unlock(&_handlerLock);
	return kept;
}

/*
 * Swift's "await commandBuffer.scheduled()" and "await commandBuffer.completed()" call
 * -__waitUntilScheduledAsync: and -__waitUntilCompletedAsync:. Each block runs once, after every
 * handler of that kind (including one added after the await), at once when all have already run,
 * and never on the submission thread. After Project Malum 9b71ed39 (MIT).
 */
- (void)dtvAwait:(void (^)(id))block completed:(int)completed
{
	if (block == NULL) {
		return;
	}
	BOOL over;

	pthread_mutex_lock(&_handlerLock);
	over = _awaitOver[completed];
	if (!over) {
		NSMutableArray **list = completed ? &_awaitCompleted : &_awaitScheduled;

		if (*list == nil) {
			*list = [[NSMutableArray alloc] init];
		}
		id copied = [block copy];

		[*list addObject:copied];
		[copied release];
	}
	pthread_mutex_unlock(&_handlerLock);
	if (over) {
		if (completed && _status == RW_CB_SCHEDULED) {
			[self dtvFence];
		}
		if (rw_on_submission_thread) {
			dispatch_async(rw_handler_queue(), ^{ block(self); });
		} else {
			block(self);
		}
	}
}

- (void)dtvFinishAwait:(int)completed
{
	pthread_mutex_lock(&_handlerLock);
	BOOL needFence = completed && [_awaitCompleted count] > 0 && _status == RW_CB_SCHEDULED;
	pthread_mutex_unlock(&_handlerLock);
	if (needFence) {
		[self dtvFence];
	}
	pthread_mutex_lock(&_handlerLock);
	_awaitOver[completed] = YES;
	NSMutableArray **list = completed ? &_awaitCompleted : &_awaitScheduled;
	NSArray *waiting = *list;
	*list = nil;
	pthread_mutex_unlock(&_handlerLock);
	if (completed && [waiting count] > 0 && _status == RW_CB_SCHEDULED) {
		[self dtvFence];
	}
	for (id block in waiting) {
		((void (^)(id))block)(self);
	}
	[waiting release];
}

- (void)__waitUntilScheduledAsync:(void (^)(id))block
{
	[self dtvAwait:block completed:0];
}

- (void)__waitUntilCompletedAsync:(void (^)(id))block
{
	[self dtvAwait:block completed:1];
}

- (void)addScheduledHandler:(void (^)(id))handler
{
	if (handler == NULL) {
		return;
	}
	{
		char who[96];

		RW_ONCE("the first scheduled handler is added by %s\n", rw_thread_say(who, sizeof(who)));
	}
	if (![self dtvKeep:handler completed:NO]) {
		[self dtvDeliver:handler];
	}
}

- (void)addCompletedHandler:(void (^)(id))handler
{
	if (handler == NULL) {
		return;
	}
	{
		char who[96];

		RW_ONCE("the first completed handler is added by %s\n", rw_thread_say(who, sizeof(who)));
	}
	if (![self dtvKeep:handler completed:YES]) {
		[self dtvDeliver:handler];
	}
}

/* Called from the one place the work is done. The order is Metal's: scheduled handlers then
 * scheduled awaits, then signals and the fence, then completed handlers then completed awaits. */
- (void)dtvDeliverHandlers
{
	NSArray *scheduled, *completed, *signals;
	BOOL hasAwaitCompleted;

	pthread_mutex_lock(&_handlerLock);
	scheduled = _scheduled;
	completed = _completed;
	signals = _signals;
	_scheduled = nil;
	_completed = nil;
	_signals = nil;
	if ([scheduled count] == 0 && [completed count] == 0 && [signals count] == 0 &&
	    [_awaitScheduled count] == 0 && [_awaitCompleted count] == 0) {
		_awaitOver[0] = YES;
		_awaitOver[1] = YES;
		pthread_mutex_unlock(&_handlerLock);
		[scheduled release];
		[completed release];
		[signals release];
		return;
	}
	hasAwaitCompleted = [_awaitCompleted count] > 0;
	pthread_mutex_unlock(&_handlerLock);

	[self dtvDeliver:^(id cb) {
		for (id handler in scheduled) {
			((void (^)(id))handler)(cb);
		}
		[(DtvMetalCommandBuffer *)cb dtvFinishAwait:0];
	}];
	[scheduled release];
	if ([signals count] > 0) {
		[self dtvFence];
		for (NSArray *pair in signals) {
			id event = pair[0];
			uint64_t value = [pair[1] unsignedLongLongValue];

			if ([event respondsToSelector:@selector(setSignaledValue:)] &&
			    (![event respondsToSelector:@selector(signaledValue)] ||
			     [(id<MTLSharedEvent>)event signaledValue] < value)) {
				[(id<MTLSharedEvent>)event setSignaledValue:value];
			}
		}
		[signals release];
	}
	if (([completed count] > 0 || hasAwaitCompleted) && _status != RW_CB_ERROR) {
		/* A completed handler or await is a promise about the GPU, so it is made true
		 * before it is kept: -dtvFence (-waitUntilCompleted) sets the status it will read. */
		[self dtvFence];
	}
	[self dtvDeliver:^(id cb) {
		for (id handler in completed) {
			((void (^)(id))handler)(cb);
		}
		[(DtvMetalCommandBuffer *)cb dtvFinishAwait:1];
	}];
	[completed release];
}

/*
 * How WindowServer ends a frame: SkyLight's MetalContext::Flush and CoreAnimation's MetalContext::flush
 * send this, and -waitUntilScheduled only if the answer is NO; the swap follows on the same thread.
 * Submitted is enough for a driver of Apple's, whose kernel holds the swap until the GPU is done with
 * the surface. Here the display copies the surface when it is swapped. _MTLCommandBuffer's own method
 * answers YES at once, the queue's list of buffers to submit being always empty here, so with
 * dtvmetal_async=2 the display copied what the surface held before the frame, and the last change of
 * a burst stayed off the screen until another one came (m27-hw-116 and 117, 2026-12-22).
 */
- (BOOL)commitAndWaitUntilSubmitted
{
	[self commit];
	if (rw_async_mode() >= 2 || rw_fence_mode([_queue device]) ||
	    __atomic_load_n(&_held, __ATOMIC_ACQUIRE)) {
		RW_ONCE("dtvmetal_async: the first -commitAndWaitUntilSubmitted waits for its buffer's run\n");
		[self dtvWait:_left != nil ? _left : _ran for:"commitAndWaitUntilSubmitted"];
	}
	return YES;
}

/* -commitWithDeadline: is an abstract entry of _MTLCommandBuffer, so inheriting it aborts
 * rather than defaulting. The deadline is for work that is worthless if it is late (a frame
 * that misses its vsync); Apple's drivers hand it to the GPU's scheduler. There is one
 * scheduler here and one priority, so the deadline cannot be honoured -- but the COMMIT
 * must happen, and a deadline that is merely unmet is a late frame while a commit that
 * never happens is a daemon waiting for ever. */
- (void)commitWithDeadline:(NSUInteger)deadline
{
	(void)deadline;
	RW_ONCE("a command buffer was committed with a deadline; this driver "
		"has one ring and no scheduler to tell, so the work is committed and the "
		"deadline is not promised\n");
	[self commit];
}

- (void)addPurgedResource:(id)resource { (void)resource; [self dtvPurgedNote]; }
- (void)addPurgedHeap:(id)heap         { (void)heap; [self dtvPurgedNote]; }

/* Metal records on a command buffer every resource of its that was purged while the buffer
 * referenced it, so that -commit can fail the buffer instead of reading pages that are
 * gone. Nothing of this driver's is ever volatile -- -setPurgeableState: answers
 * MTLPurgeableStateNonVolatile for every resource, which is what they are -- so a report
 * here means Metal and this driver disagree about a resource, and that is worth a line
 * rather than a silent buffer that fails later for no stated reason. */
- (void)dtvPurgedNote
{
	RW_ONCE("Metal reported a purged resource on a command buffer, but "
		"nothing this driver allocates is volatile; the report is noted and the "
		"buffer is not failed\n");
}


@end

/*
 * What an encoder is given is the encoder's from then on, as Metal says: a program may let go of a sampler, a texture or
 * a pipeline between the call that sets it and the draw. (A recorded work retains what it names, but only from the draw.)
 */
static inline void
rw_keep(id *slot, id object)
{
	id old = *slot;

	if (old != object) {
		*slot = [object retain];
		[old release];
	}
}

static void
rw_let_go(id *slots, unsigned count)
{
	for (unsigned i = 0; i < count; i++) {
		[slots[i] release];
		slots[i] = nil;
	}
}

@implementation DtvMetalRenderEncoder {
	DtvMetalCommandBuffer *_commandBuffer;   /* not retained: it owns the encoder */
	DtvMetalRenderPipeline *_pipeline;
	id _color[8];
	unsigned _colorCount;
	/* each attachment's MTLRenderPassColorAttachmentDescriptor level and slice: the window server's
	 * variable blur renders its pyramid into levels 1, 2, ... of one texture (rwa_draw.color_level) */
	unsigned _colorLevel[8], _colorSlice[8];
	/* where each attachment is resolved to at the end of the pass (endEncoding), or nil */
	id _depthView;   /* _depth, when it is a view this encoder made */
	id _resolveTo[8];
	unsigned _resolveLevel[8], _resolveSlice[8];
	float _clearColor[8][4];
	unsigned _clearMask;
	BOOL _drew;                     /* a draw has been recorded in this pass */
	id _indirect;                   /* the next draw's arguments are here (an indirect draw) */
	NSUInteger _indirectOffset;
	unsigned _cullMode, _winding, _fillMode, _depthClamp;   /* raster state, Metal's enums */
	BOOL _openGLClip;               /* the pass is OpenGL's: rwa_draw.opengl_clip */
	float _blendColor[4];
	float _depthBias[3];
	id _depth;
	id _depthStencilState;
	float _clearDepth;
	unsigned _clearStencil;
	BOOL _clearsDepth, _clearsStencil;
	unsigned _stencilReference[2];
	float _depthRange[2];
	BOOL _hasDepthRange;
	float _viewport[4];
	BOOL _hasViewport;
	unsigned _scissor[4];
	BOOL _hasScissor;
	id _vertexBuffers[RW_MAX_BUFFERS];
	NSUInteger _vertexBufferOffsets[RW_MAX_BUFFERS];
	id _fragmentBuffers[RW_MAX_BUFFERS];
	NSUInteger _fragmentBufferOffsets[RW_MAX_BUFFERS];
	id _fragmentTextures[RW_MAX_BUFFERS];
	id _fragmentSamplers[RW_MAX_BUFFERS];
	/* -setFragmentSamplerState:lodMinClamp:lodMaxClamp:atIndex:'s range per slot; _fragmentSamplerClamped[i] says
	 * it is one */
	float _fragmentSamplerLod[RW_MAX_BUFFERS][2];
	BOOL _fragmentSamplerClamped[RW_MAX_BUFFERS];
	unsigned _vertexBufferCount, _fragmentBufferCount;
	unsigned _fragmentTextureCount, _fragmentSamplerCount;
	BOOL _complained;
	/* dtvmetal_ycbcr: the attachments that are targets of two planes, each drawn as its picture, retained, which
	 * the end of the pass stores; whether one has none; as far as the draws reach; and where the pass's works begin */
	DtvMetalYCbCrTexture *_planes[8];
	id _picture[8];
	BOOL _anyPlanes, _planesCleared[8], _planesLost;
	MTLScissorRect _reach;
	NSUInteger _firstWork;
	/* occlusion queries (setVisibilityResultMode:offset:), after Project Malum 1e73950d (MIT) */
	id _held[9];   /* the attachments as the pass names them, retained: eight colours and a depth */
	id _visibilityBuffer;
	BOOL _visibilityAccumulate;
	unsigned _visibilityMode;
	size_t _visibilityOffset;
	uint64_t _visibilityPass;
	BOOL _visibilityNamedDirty;
}

- (instancetype)initWithDtvCommandBuffer:(DtvMetalCommandBuffer *)commandBuffer
				  descriptor:(MTLRenderPassDescriptor *)descriptor
{
	self = [super initWithCommandBuffer:commandBuffer];
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	/* macOS's OpenGL sets it, and leaves clip z as OpenGL has it: with Metal's volume all that lies in front of
	 * z = 0 was cut away, a VLC film first (its quad is at -1), where the pass has a depth attachment */
	SEL openGL = sel_getUid("openGLModeEnabled");
	_openGLClip = [descriptor respondsToSelector:openGL] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(descriptor, openGL);

	/* What the pass is drawing into, and whether it begins by clearing. Metal keeps this in
	 * the pass descriptor rather than in the pipeline, so it belongs to the encoder. */
	for (unsigned i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *attachment =
		    [[descriptor colorAttachments] objectAtIndexedSubscript:i];
		id texture = attachment != nil ? [attachment texture] : nil;

		if (texture == nil) {
			continue;
		}
		_color[i] = texture;
		rw_keep(&_held[i], texture);
		_colorCount = i + 1;
		_colorLevel[i] = (unsigned)[attachment level];
		_colorSlice[i] = (unsigned)[attachment slice];
		/*
		 * A resolve is the one thing a multisample pass asks for that this driver
		 * cannot do, and it is said out loud rather than ignored. The compiler
		 * library makes multisample attachments and renders into them
		 * (docs/metal.md 10.34), but it stores what it has and resolves nothing --
		 * so for an application the one-sample texture it means to READ is the
		 * resolveTexture, and that one would come back holding whatever it held
		 * before. Silence here would read as a pass that drew nothing. The same
		 * goes for MTLStoreActionMultisampleResolve on the depth attachment, which
		 * nothing has asked for yet.
		 */
		NSUInteger store = [attachment storeAction];

		/* THE RESOLVE, as a copy into the resolveTexture once the pass is drawn (endEncoding):
		 * the library's texture copy blits a multisample source, which is Gallium's resolve.
		 * RenderBox (SwiftUI, SpringBoard's icons and widgets) draws into an attachment and
		 * asks for its resolve, and with none the texture it shows held nothing (run glass21). */
		if ((store == MTLStoreActionMultisampleResolve ||
		     store == MTLStoreActionStoreAndMultisampleResolve) &&
		    [attachment resolveTexture] != nil) {
			_resolveTo[i] = [[attachment resolveTexture] retain];
			_resolveLevel[i] = (unsigned)[attachment resolveLevel];
			_resolveSlice[i] = (unsigned)[attachment resolveSlice];
		}
		if (i < 8 && [attachment loadAction] == MTLLoadActionClear) {
			MTLClearColor c = [attachment clearColor];

			_clearColor[i][0] = (float)c.red;
			_clearColor[i][1] = (float)c.green;
			_clearColor[i][2] = (float)c.blue;
			_clearColor[i][3] = (float)c.alpha;
			_clearMask |= 1u << i;
		}
		if (rw_ycbcr_texture(texture) != nil) {
			_planes[i] = [texture retain];
			_picture[i] = [[_planes[i]->_target picture] retain];
			_color[i] = _picture[i];
			_planesCleared[i] = (_clearMask >> i) & 1u;
			_planesLost = _planesLost || _picture[i] == nil;
			_anyPlanes = YES;
			_firstWork = [commandBuffer dtvWorkCount];
		}
	}
	/*
	 * The depth/stencil attachment, which is two descriptors over one texture: for
	 * MTLPixelFormatDepth32Float_Stencil8 an application sets the same texture on
	 * both, and for a depth-only format it sets only the first. So whichever of the
	 * two carries a texture is the attachment, and both carrying DIFFERENT textures is
	 * refused out loud -- a Gallium framebuffer has one zsbuf, and quietly taking the
	 * depth one would drop the stencil half of what was asked for.
	 *
	 * Each aspect keeps its own load action, because the one struct Metal has behind
	 * both descriptors holds clearDepth and clearStencil separately
	 * (MTLRenderPassAttachmentDescriptorPrivate) and a pass that clears the depth and
	 * loads the stencil is an ordinary pass.
	 */
	MTLRenderPassDepthAttachmentDescriptor *za = [descriptor depthAttachment];
	MTLRenderPassStencilAttachmentDescriptor *sa = [descriptor stencilAttachment];
	id ztex = [za texture];
	id stex = [sa texture];

	if (ztex != nil && stex != nil && ztex != stex) {
		rw_print("the depth attachment and the stencil attachment are two "
		         "different textures; one texture carries both aspects here, so this "
		         "pass is encoded with neither\n");
	} else {
		MTLRenderPassAttachmentDescriptor *at = ztex != nil ? (MTLRenderPassAttachmentDescriptor *)za
		                                                    : (MTLRenderPassAttachmentDescriptor *)sa;

		_depth = ztex != nil ? ztex : stex;
		rw_keep(&_held[8], _depth);
		if ([at level] != 0 || [at slice] != 0) {
			/* the library draws into the first level and slice of a depth attachment: a view that
			 * starts at the ones named (a cascade of shadow maps is the slices of one array) */
			_depthView = [_depth newTextureViewWithPixelFormat:[_depth pixelFormat]
							       textureType:[(id<MTLTexture>)_depth sampleCount] > 1
							                       ? MTLTextureType2DMultisample
							                       : MTLTextureType2D
								    levels:NSMakeRange([at level], 1)
								    slices:NSMakeRange([at slice], 1)];
			_depth = _depthView;
		}
		if (ztex != nil && [za loadAction] == MTLLoadActionClear) {
			_clearDepth = (float)[za clearDepth];
			_clearsDepth = YES;
		}
		if (stex != nil && [sa loadAction] == MTLLoadActionClear) {
			_clearStencil = (unsigned)[sa clearStencil];
			_clearsStencil = YES;
		}
	}
	if (!rw_compositor() && rw_queries_available()) {
		id vis = [descriptor visibilityResultBuffer];

		if (vis != nil && [vis isKindOfClass:[DtvMetalBuffer class]]) {
			static uint64_t rw_vis_pass_seq;
			SEL typeSel = sel_registerName("visibilityResultType");

			_visibilityBuffer = [vis retain];
			_visibilityPass = __atomic_add_fetch(&rw_vis_pass_seq, 1, __ATOMIC_RELAXED);
			if ([descriptor respondsToSelector:typeSel]) {
				_visibilityAccumulate =
				    ((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, typeSel) == 1;
			}
		}
	}
	return self;
}

- (id)device { return [_commandBuffer device]; }

- (void)setRenderPipelineState:(id)state { rw_keep((id *)&_pipeline, state); }

/*
 * One table, two meanings, and the offset is no longer thrown away.
 *
 * Metal keeps vertex streams and the vertex stage's [[buffer(n)]] arguments in the SAME
 * table, and which an index is depends on the pipeline's vertex descriptor -- which may
 * not even be set yet when this is called. So the offset is RECORDED here and judged at
 * the draw: for a stream it is Metal's own `offset:` and goes to the library, and for a
 * buffer argument it is still unimplemented and the draw says so by name, having the
 * pipeline's own mask to tell the two apart. Dropping it here is what would draw the
 * wrong mesh out of a buffer that holds several.
 */
- (void)setVertexBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("vertex buffer %lu is past this driver's limit of %u\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		_complained = YES;
		return;
	}
	rw_keep(&_vertexBuffers[index], buffer);
	_vertexBufferOffsets[index] = offset;
	if (index + 1 > _vertexBufferCount) {
		_vertexBufferCount = (unsigned)index + 1;
	}
}

/*
 * And the fragment stage's table, which is now the same shape as the vertex one: the
 * offset is RECORDED and judged at the draw rather than refused here.
 *
 * It used to be refused on the spot, because the contract bound whole buffers and
 * ignoring an offset would read the wrong bytes quietly. An ARGUMENT BUFFER is bound
 * through this very call with an offset of its own -- Metal lets one allocation hold many
 * encodings and the offset is which one -- and whether index n is a set or a plain buffer
 * argument is the pipeline's answer and may not be known yet when this is called. So the
 * draw decides: a set takes the offset, a buffer argument with a non-zero offset is still
 * refused there, by name.
 */
- (void)setFragmentBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("fragment buffer %lu is past this driver's limit of %u\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		_complained = YES;
		return;
	}
	rw_keep(&_fragmentBuffers[index], buffer);
	_fragmentBufferOffsets[index] = offset;
	if (index + 1 > _fragmentBufferCount) {
		_fragmentBufferCount = (unsigned)index + 1;
	}
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger offset = 0;
	id buffer = [(DtvMetalDevice *)[self device] dtvBufferForBytes:bytes length:length offset:&offset];

	if (buffer != nil) {
		[self setVertexBuffer:buffer offset:offset atIndex:index];
	}
}

- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger offset = 0;
	id buffer = [(DtvMetalDevice *)[self device] dtvBufferForBytes:bytes length:length offset:&offset];

	if (buffer != nil) {
		[self setFragmentBuffer:buffer offset:offset atIndex:index];
	}
}

- (void)setFragmentTexture:(id)texture atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	if (_anyPlanes && texture != nil && texture == _planes[0]) {
		/* its own target: as it is, for the pixel that is drawn */
		rw_keep(&_fragmentTextures[index], _picture[0]);
	} else {
		rw_keep(&_fragmentTextures[index], rw_ycbcr_sampled(texture, _commandBuffer));
	}
	if (index + 1 > _fragmentTextureCount) {
		_fragmentTextureCount = (unsigned)index + 1;
	}
}

- (void)setFragmentSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	rw_keep(&_fragmentSamplers[index], sampler);
	_fragmentSamplerClamped[index] = NO;
	if (index + 1 > _fragmentSamplerCount) {
		_fragmentSamplerCount = (unsigned)index + 1;
	}
}

/*
 * The viewport, of which exactly one half is served and the other half is declined, and the
 * split is the contract's: rwa_draw carries znear and zfar and carries no rectangle, because
 * the library's draw always covers the whole attachment.
 *
 * The depth range half is not a convenience either. It is the only thing in Metal that moves
 * a quad in z through this driver -- the generated vertex stage puts all four corners at
 * clip z = 0, and Metal's NDC z starts at 0 on the near plane, so the window depth of what
 * is drawn is znear exactly. Without it every draw here would be at depth 0 and no depth
 * test could ever be measured on the device.
 *
 * The rectangle half says so once, as it did before: a viewport silently ignored draws the
 * right triangle in the wrong place.
 */
- (void)setViewport:(MTLViewport)viewport
{
	id first = _colorCount > 0 ? _color[0] : _depth;
	NSUInteger w = [first width], h = [first height];

	_hasViewport = viewport.originX != 0.0 || viewport.originY != 0.0 ||
	    (NSUInteger)viewport.width != w || (NSUInteger)viewport.height != h;
	_viewport[0] = (float)viewport.originX;
	_viewport[1] = (float)viewport.originY;
	_viewport[2] = (float)viewport.width;
	_viewport[3] = (float)viewport.height;
	_depthRange[0] = (float)viewport.znear;
	_depthRange[1] = (float)viewport.zfar;
	_hasDepthRange = YES;
}
- (void)setScissorRect:(MTLScissorRect)rect
{
	id first = _colorCount > 0 ? _color[0] : _depth;

	_hasScissor = rect.x != 0 || rect.y != 0 || rect.width != [first width] || rect.height != [first height];
	_scissor[0] = (unsigned)rect.x;
	_scissor[1] = (unsigned)rect.y;
	_scissor[2] = (unsigned)rect.width;
	_scissor[3] = (unsigned)rect.height;
}
/* Raster state, kept on the encoder as Metal keeps it and handed to each draw (rwa_draw): every
 * draw was two-sided, filled, clipped and unbiased whatever was set here. */
- (void)setCullMode:(NSUInteger)mode                  { _cullMode = mode <= 2 ? (unsigned)mode : 0; }
- (void)setFrontFacingWinding:(NSUInteger)winding     { _winding = winding == 1; }
- (void)setTriangleFillMode:(NSUInteger)mode          { _fillMode = mode == 1; }

/* The depth/stencil state, recorded like the pipeline state: nothing runs at encode time,
 * so what a draw tests against is whatever was bound when that draw was encoded. A state
 * from another driver -- or nil, which is Metal's "no test, no write" -- is passed on as
 * nil, and the library draws with its own zeroed state, which is the same thing. */
- (void)setDepthStencilState:(id)state
{
	if (state != nil && ![state isKindOfClass:[DtvMetalDepthStencilState class]]) {
		rw_print("this depth/stencil state is a %s and not one of ours, so "
		         "it cannot be bound; this pass draws with no depth test\n",
		         class_getName(object_getClass(state)));
		state = nil;
	}
	rw_keep(&_depthStencilState, state);
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a
{
	_blendColor[0] = r;
	_blendColor[1] = g;
	_blendColor[2] = b;
	_blendColor[3] = a;
}

- (void)recordDraw:(NSUInteger)primitive
       vertexStart:(NSUInteger)start
	     count:(NSUInteger)count
       indexBuffer:(id)indexBuffer
	 indexType:(NSUInteger)indexType
       indexOffset:(NSUInteger)indexOffset
	baseVertex:(NSInteger)baseVertex
     instanceCount:(NSUInteger)instances
      baseInstance:(NSUInteger)baseInstance
{
	if (_planesLost) {
		return;   /* a recording misses what this pass draws; -endEncoding says so */
	}
	DtvMetalWork *work = [[DtvMetalWork alloc] init];

	if (_pipeline == nil || (_colorCount == 0 && _depth == nil)) {
		rw_print("this draw has %s and is dropped\n",
		         _pipeline == nil ? "no pipeline state" : "nothing to draw into");
		[work release];
		return;
	}
	/*
	 * What the contract carries in 32 bits and Metal hands over in 64. These are not
	 * limits of this driver's choosing: `index_bias` in Gallium is a signed int and
	 * instance counts there are unsigned, so a number that does not fit is a number
	 * that would be recorded as a DIFFERENT number -- a base vertex of 2^32 as 0, and
	 * an instance count of 2^32 + 3 as 3. Saying so is the only answer that is not a
	 * wrong picture.
	 */
	if (baseVertex < INT32_MIN || baseVertex > INT32_MAX || instances > UINT32_MAX ||
	    baseInstance > UINT32_MAX || count > UINT32_MAX || start > UINT32_MAX) {
		rw_print("this draw does not fit the contract's 32 bits (count %lu, "
		         "start %lu, base vertex %ld, %lu instances from %lu) and is dropped "
		         "rather than wrapped\n", (unsigned long)count, (unsigned long)start,
		         (long)baseVertex, (unsigned long)instances, (unsigned long)baseInstance);
		[work release];
		return;
	}
	/* Said at the draw and not at the pass, because it is the pipeline that knows:
	 * Metal drops a [[depth]] write when there is no depth attachment, and so does
	 * this -- but a caller measuring such a shader would otherwise be left reading a
	 * colour attachment that holds its clear value and nothing else. */
	if ([_pipeline writesDepth] && _depth == nil && !_complained) {
		rw_print("this pipeline's fragment shader stores to [[depth]] and "
		         "this pass has no depth attachment, so those writes go nowhere\n");
		_complained = YES;
	}
	work->render = _pipeline;
	work->colorCount = _colorCount;
	for (unsigned i = 0; i < _colorCount; i++) {
		work->color[i] = _color[i];
		work->colorLevel[i] = _colorLevel[i];
		work->colorSlice[i] = _colorSlice[i];
	}
	work->clearMask = _clearMask;
	memcpy(work->clearColor, _clearColor, sizeof(work->clearColor));
	work->depth = _depth;
	work->depthStencilState = _depthStencilState;
	work->clearDepth = _clearDepth;
	work->clearStencil = _clearStencil;
	work->clearsDepth = _clearsDepth;
	work->clearsStencil = _clearsStencil;
	work->stencilReference[0] = _stencilReference[0];
	work->stencilReference[1] = _stencilReference[1];
	work->visibilityPass = _visibilityPass;
	if (_visibilityMode != 0 && _visibilityBuffer != nil) {
		work->visibilityBuffer = _visibilityBuffer;
		work->visibilityOffset = _visibilityOffset;
		work->visibilityMode = _visibilityMode;
		work->visibilityAccumulate = _visibilityAccumulate;
		_visibilityNamedDirty = NO;
	}
	work->depthRange[0] = _depthRange[0];
	work->depthRange[1] = _depthRange[1];
	work->hasDepthRange = _hasDepthRange;
	memcpy(work->viewport, _viewport, sizeof(_viewport));
	work->hasViewport = _hasViewport;
	memcpy(work->scissor, _scissor, sizeof(_scissor));
	work->hasScissor = _hasScissor;
	work->primitive = (unsigned)primitive;
	work->vertexStart = (unsigned)start;
	work->vertexCount = (unsigned)count;
	work->indexBuffer = indexBuffer;
	work->indexType = (unsigned)indexType;
	work->indexBufferOffset = indexOffset;
	work->baseVertex = (int)baseVertex;
	work->instanceCount = (unsigned)instances;
	work->baseInstance = (unsigned)baseInstance;
	work->indirectBuffer = _indirect;
	work->indirectOffset = (size_t)_indirectOffset;
	memcpy(work->blendColor, _blendColor, sizeof(_blendColor));
	work->cullMode = _cullMode;
	work->winding = _winding;
	work->fillMode = _fillMode;
	work->depthClamp = _depthClamp;
	work->openGLClip = _openGLClip;
	memcpy(work->depthBias, _depthBias, sizeof(_depthBias));
	work->vertexBufferCount = _vertexBufferCount;
	for (unsigned i = 0; i < _vertexBufferCount; i++) {
		work->vertexBuffers[i] = _vertexBuffers[i];
		work->vertexBufferOffsets[i] = (size_t)_vertexBufferOffsets[i];
	}
	work->count = _fragmentBufferCount;
	for (unsigned i = 0; i < _fragmentBufferCount; i++) {
		work->buffers[i] = _fragmentBuffers[i];
		work->bufferOffsets[i] = (size_t)_fragmentBufferOffsets[i];
	}
	work->textureCount = _fragmentTextureCount;
	for (unsigned i = 0; i < _fragmentTextureCount; i++) {
		work->textures[i] = _fragmentTextures[i];
	}
	work->samplerCount = _fragmentSamplerCount;
	for (unsigned i = 0; i < _fragmentSamplerCount; i++) {
		work->samplers[i] = _fragmentSamplers[i];
		work->samplerClamped[i] = _fragmentSamplerClamped[i];
		work->samplerLod[i][0] = _fragmentSamplerLod[i][0];
		work->samplerLod[i][1] = _fragmentSamplerLod[i][1];
	}
	[_commandBuffer recordWork:work];
	[work release];
	/* the load actions happen once, before the pass's first draw: a later draw that cleared
	 * again wiped everything drawn before it in the pass (black where it had drawn) */
	_clearMask = 0;
	_clearsDepth = NO;
	_clearsStencil = NO;
	_drew = YES;
	if (_anyPlanes) {
		[self dtvReach];
	}
}

/* A draw into a target of two planes: how far it may reach, which is all that is loaded and stored for it. */
- (void)dtvReach
{
	const NSUInteger width = [_color[0] width], height = [_color[0] height];
	const NSUInteger x = _hasScissor ? MIN(_scissor[0], width) : 0, y = _hasScissor ? MIN(_scissor[1], height) : 0;
	const NSUInteger right = _hasScissor ? MIN((NSUInteger)_scissor[0] + _scissor[2], width) : width;
	const NSUInteger bottom = _hasScissor ? MIN((NSUInteger)_scissor[1] + _scissor[3], height) : height;

	if (right <= x || bottom <= y) {
		return;
	}
	if (_reach.width == 0) {
		_reach = (MTLScissorRect){ x, y, right - x, bottom - y };
		return;
	}
	const NSUInteger left = MIN(_reach.x, x), top = MIN(_reach.y, y);

	_reach = (MTLScissorRect){ left, top, MAX(_reach.x + _reach.width, right) - left,
				   MAX(_reach.y + _reach.height, bottom) - top };
}

/* The end of a pass over targets of two planes: what was drawn into their pictures goes to the surfaces. */
- (void)dtvStorePlanes
{
	for (unsigned i = 0; i < 8; i++) {
		const MTLScissorRect all = { 0, 0, [_picture[i] width], [_picture[i] height] };

		if (_planes[i] != nil &&
		    (_picture[i] == nil ||
		     ((_planesCleared[i] || _reach.width != 0) &&
		      ![_planes[i]->_target store:_picture[i] in:(id)_commandBuffer box:_planesCleared[i] ? all : _reach
					  cleared:_planesCleared[i] first:_firstWork]))) {
			RW_AGAIN("a recording misses a pass of WindowServer's: its surface could not be drawn into\n");
		}
		[_picture[i] release];
		[_planes[i] release];
		_picture[i] = nil;
		_planes[i] = nil;
	}
	_anyPlanes = _planesLost = NO;
}

- (void)drawPrimitives:(NSUInteger)primitive
	   vertexStart:(NSUInteger)start
	   vertexCount:(NSUInteger)count
{
	[self recordDraw:primitive vertexStart:start count:count indexBuffer:nil indexType:0
	     indexOffset:0 baseVertex:0 instanceCount:1 baseInstance:0];
}

- (void)drawPrimitives:(NSUInteger)primitive
	   vertexStart:(NSUInteger)start
	   vertexCount:(NSUInteger)count
	 instanceCount:(NSUInteger)instances
{
	[self recordDraw:primitive vertexStart:start count:count indexBuffer:nil indexType:0
	     indexOffset:0 baseVertex:0 instanceCount:instances baseInstance:0];
}

/*
 * The rest of what MTLRenderCommandEncoder requires. Each is here for the reason the
 * device's own 44 were: a selector that is absent aborts the caller, and an application's
 * encoder sends a good many of these without thinking about it.
 *
 * The division is deliberate. A form that can be served by the single-binding path forwards
 * to it. A form that cannot be served -- the INDIRECT draws, whose whole argument list is
 * read out of a buffer the GPU may be writing -- DECLINES out loud, because drawing the
 * wrong primitives is worse than drawing none. A form that is merely state we do not vary
 * yet (store actions: we always store; residency: everything is resident) is a no-op, and
 * that is said here rather than guessed at by the next reader.
 */
- (void)setVertexBuffers:(const id *)buffers
		 offsets:(const NSUInteger *)offsets
	       withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}

- (void)setFragmentBuffers:(const id *)buffers
		   offsets:(const NSUInteger *)offsets
		 withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}

/* The offset alone, which an application changes between draws out of one buffer. It is
 * the same table entry -setVertexBuffer:offset:atIndex: filled, so it is the same field:
 * for a stream the library honours it, and for a buffer argument the draw says it cannot
 * (it has the pipeline's mask and this method has not). */
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	_vertexBufferOffsets[index] = offset;
	if (index + 1 > _vertexBufferCount) {
		_vertexBufferCount = (unsigned)index + 1;
	}
}

/* The same for the fragment stage, and now with the same answer as the vertex one: the
 * offset is recorded against the index already bound there, and the draw judges it. An
 * application that moves an argument buffer's offset between draws -- which is the
 * ordinary way to walk a table of encodings -- is doing nothing this driver has to
 * refuse. */
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	_fragmentBufferOffsets[index] = offset;
	if (index + 1 > _fragmentBufferCount) {
		_fragmentBufferCount = (unsigned)index + 1;
	}
}

- (void)setVertexTexture:(id)texture atIndex:(NSUInteger)index
{
	(void)texture; (void)index;   /* the contract binds textures to the fragment stage only */
}
- (void)setVertexTextures:(const id *)textures withRange:(NSRange)range
{
	(void)textures; (void)range;
}
- (void)setVertexSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	(void)sampler; (void)index;
}
- (void)setVertexSamplerState:(id)sampler
		  lodMinClamp:(float)lodMin
		  lodMaxClamp:(float)lodMax
		      atIndex:(NSUInteger)index
{
	(void)sampler; (void)lodMin; (void)lodMax; (void)index;
}
- (void)setVertexSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	(void)samplers; (void)range;
}
- (void)setFragmentTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentTexture:textures[i] atIndex:range.location + i];
	}
}
- (void)setFragmentSamplerState:(id)sampler
		    lodMinClamp:(float)lodMin
		    lodMaxClamp:(float)lodMax
			atIndex:(NSUInteger)index
{
	[self setFragmentSamplerState:sampler atIndex:index];
	if (index < RW_MAX_BUFFERS) {
		_fragmentSamplerLod[index][0] = lodMin;
		_fragmentSamplerLod[index][1] = lodMax;
		_fragmentSamplerClamped[index] = YES;
	}
}
- (void)setFragmentSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentSamplerState:samplers[i] atIndex:range.location + i];
	}
}

- (void)drawPrimitives:(NSUInteger)primitive
	   vertexStart:(NSUInteger)start
	   vertexCount:(NSUInteger)count
	 instanceCount:(NSUInteger)instances
	  baseInstance:(NSUInteger)base
{
	[self recordDraw:primitive vertexStart:start count:count indexBuffer:nil indexType:0
	     indexOffset:0 baseVertex:0 instanceCount:instances baseInstance:base];
}

/*
 * Indexed drawing, which is what every drawing call in a real application is. All three
 * direct forms are one call here, because that is what they are in Metal: the shorter two
 * are the longest with instanceCount 1, baseVertex 0 and baseInstance 0, and Metal's own
 * header documents them that way (the parameter lists are identical as far as they go).
 *
 * Nothing is checked here except what the LIBRARY cannot check: that there is an index
 * buffer at all, and that it is one of ours (its Gallium resource is what the draw needs,
 * and a buffer allocated on the kernel path has none -- -mesaBuffer is nil for it, and
 * nil in the draw would read as "not indexed", which is the vertices in the wrong order).
 * The index type, the offset against the index size, the count against the buffer's
 * length and the indices against the quad are all refused BY NAME in air_metal.c, and
 * that refusal reaches the application as the command buffer's NSError, with the numbers
 * in it. Two readers of the same rule is how the two drift apart.
 */
- (void)drawIndexedPrimitives:(NSUInteger)primitive
		   indexCount:(NSUInteger)count
		    indexType:(NSUInteger)type
		  indexBuffer:(id)buffer
	    indexBufferOffset:(NSUInteger)offset
		instanceCount:(NSUInteger)instances
		   baseVertex:(NSInteger)baseVertex
		 baseInstance:(NSUInteger)baseInstance
{
	if (buffer == nil) {
		rw_print("an indexed draw with no index buffer is refused rather "
		         "than drawn as if the indices were 0, 1, 2, ...\n");
		return;
	}
	[self recordDraw:primitive vertexStart:0 count:count indexBuffer:buffer
		indexType:type indexOffset:offset baseVertex:baseVertex
	    instanceCount:instances baseInstance:baseInstance];
}
- (void)drawIndexedPrimitives:(NSUInteger)primitive
		   indexCount:(NSUInteger)count
		    indexType:(NSUInteger)type
		  indexBuffer:(id)buffer
	    indexBufferOffset:(NSUInteger)offset
{
	[self drawIndexedPrimitives:primitive indexCount:count indexType:type
			indexBuffer:buffer indexBufferOffset:offset instanceCount:1
			 baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(NSUInteger)primitive
		   indexCount:(NSUInteger)count
		    indexType:(NSUInteger)type
		  indexBuffer:(id)buffer
	    indexBufferOffset:(NSUInteger)offset
		instanceCount:(NSUInteger)instances
{
	[self drawIndexedPrimitives:primitive indexCount:count indexType:type
			indexBuffer:buffer indexBufferOffset:offset
		      instanceCount:instances baseVertex:0 baseInstance:0];
}

/*
 * The INDIRECT forms, which were absent from this class altogether until now -- and
 * absent is the one answer that aborts the application, with our class's name on the
 * selector (10.1). They are the fourth -drawIndexedPrimitives: overload and the second
 * -drawPrimitives:, and what they ask for is the draw's whole argument list out of a
 * buffer: MTLDrawPrimitivesIndirectArguments and MTLDrawIndexedPrimitivesIndirect-
 * Arguments, five 32-bit words at an offset.
 *
 * They decline, and the reason is not that the words are hard to read -- the processor
 * can read them, this buffer is mapped. It is that the point of an indirect draw is a
 * count the GPU writes, and this library validates an indexed draw ON THE PROCESSOR
 * before it makes it: the index count against the buffer's length, the indices against
 * the quad. A count read here would be the count at encode time and not the one the GPU
 * will have written, so what came out would be a picture of the wrong number of
 * primitives -- and it would read as a result.
 *
 * Nothing in Metal makes this unreachable for an application, so this says so out loud
 * rather than drawing nothing silently.
 */
- (void)drawPrimitives:(NSUInteger)primitive
	indirectBuffer:(id)indirectBuffer
  indirectBufferOffset:(NSUInteger)offset
{
	if (![indirectBuffer isKindOfClass:[DtvMetalBuffer class]]) {
		rw_print("an indirect draw's arguments are in a %s and not one of our buffers, "
		         "and this draw is dropped\n",
		         indirectBuffer ? class_getName(object_getClass(indirectBuffer)) : "nil");
		return;
	}
	/* recorded with the counts to come: they are read when the draw runs (runDraw) */
	_indirect = indirectBuffer;
	_indirectOffset = offset;
	[self recordDraw:primitive vertexStart:0 count:1 indexBuffer:nil indexType:0 indexOffset:0
	      baseVertex:0 instanceCount:1 baseInstance:0];
	_indirect = nil;
}
- (void)drawIndexedPrimitives:(NSUInteger)primitive
		    indexType:(NSUInteger)type
		  indexBuffer:(id)buffer
	    indexBufferOffset:(NSUInteger)offset
	       indirectBuffer:(id)indirectBuffer
	 indirectBufferOffset:(NSUInteger)indirectOffset
{
	if (![indirectBuffer isKindOfClass:[DtvMetalBuffer class]]) {
		rw_print("an indirect draw's arguments are in a %s and not one of our buffers, "
		         "and this draw is dropped\n",
		         indirectBuffer ? class_getName(object_getClass(indirectBuffer)) : "nil");
		return;
	}
	_indirect = indirectBuffer;
	_indirectOffset = indirectOffset;
	[self recordDraw:primitive vertexStart:0 count:1 indexBuffer:buffer indexType:type
	     indexOffset:offset baseVertex:0 instanceCount:1 baseInstance:0];
	_indirect = nil;
}

/* Raster state the contract does not carry yet. Collected here with one line each so that
 * the next person can see at a glance what the draw ignores. */
- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count
{
	if (count > 1 && !_complained) {
		rw_print("%lu viewports are not implemented; the first one is "
		         "taken\n", (unsigned long)count);
		_complained = YES;
	}
	if (count >= 1 && viewports != NULL) {
		[self setViewport:viewports[0]];
	}
}
- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count
{
	if (count >= 1 && rects != NULL) {
		[self setScissorRect:rects[0]];   /* (one viewport here, so one scissor) */
	}
}
/* MTLDepthClipModeClip is what the library's rasterizer state does (depth_clip_near and
 * _far are both on); MTLDepthClipModeClamp, which keeps a primitive outside the depth range
 * and clamps its z instead, is a different picture and the contract has nowhere to ask for
 * it. Said once rather than ignored. */
- (void)setDepthClipMode:(NSUInteger)mode
{
	_depthClamp = mode == MTLDepthClipModeClamp;
}
- (void)setDepthBias:(float)bias slopeScale:(float)scale clamp:(float)clamp
{
	_depthBias[0] = bias;
	_depthBias[1] = scale;
	_depthBias[2] = clamp;
}
/* The stencil reference, which Metal keeps on the encoder and not in the state object, so
 * it is recorded with the draw like the clear colour. */
- (void)setStencilReferenceValue:(uint32_t)value
{
	_stencilReference[0] = value;
	_stencilReference[1] = value;
}
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back
{
	_stencilReference[0] = front;
	_stencilReference[1] = back;
}
/* Record a named visibility place that saw no draw before mode/offset changed or pass ended. */
- (void)dtvFlushVisibilityPlace
{
	if (!_visibilityNamedDirty || _visibilityMode == 0 || _visibilityBuffer == nil) {
		_visibilityNamedDirty = NO;
		return;
	}
	DtvMetalWork *work = [[DtvMetalWork alloc] init];

	work->visibilityOnly = YES;
	work->visibilityBuffer = _visibilityBuffer;
	work->visibilityOffset = _visibilityOffset;
	work->visibilityMode = _visibilityMode;
	work->visibilityAccumulate = _visibilityAccumulate;
	work->visibilityPass = _visibilityPass;
	[_commandBuffer recordWork:work];
	[work release];
	_visibilityNamedDirty = NO;
}
/* Occlusion queries (semantics after Project Malum 1e73950d, MIT). */
- (void)setVisibilityResultMode:(NSUInteger)mode offset:(NSUInteger)offset
{
	if (rw_compositor() || !rw_queries_available()) {
		return;
	}
	if (mode == _visibilityMode && (mode == 0 || offset == _visibilityOffset)) {
		return;
	}
	[self dtvFlushVisibilityPlace];
	_visibilityMode = 0;
	_visibilityOffset = 0;
	_visibilityNamedDirty = NO;
	if (mode == 0) {
		return;
	}
	if (mode > 2) {
		RW_ONCE("setVisibilityResultMode:%lu: unknown mode, ignoring\n",
			(unsigned long)mode);
		return;
	}
	if (_visibilityBuffer == nil) {
		RW_ONCE("setVisibilityResultMode: pass has no visibilityResultBuffer, ignoring\n");
		return;
	}
	NSUInteger len = [(DtvMetalBuffer *)_visibilityBuffer length];

	if (offset % 8 != 0) {
		RW_ONCE("setVisibilityResultMode: offset %lu is not a multiple of 8, ignoring\n",
			(unsigned long)offset);
		return;
	}
	if (len < 8 || offset > len - 8) {
		RW_ONCE("setVisibilityResultMode: offset %lu lies outside visibilityResultBuffer "
			"of %lu bytes, ignoring\n",
			(unsigned long)offset, (unsigned long)len);
		return;
	}
	_visibilityMode = (unsigned)mode;
	_visibilityOffset = (size_t)offset;
	_visibilityNamedDirty = YES;
}
- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const void *)mappings
{
	(void)count; (void)mappings;
}

/*
 * We always store what was drawn, so these record nothing; saying it here is cheaper than
 * leaving the next reader to wonder whether a discarded attachment would be honoured.
 *
 * That is now also true of the depth attachment, and there it is more than tidiness: the
 * only thing MTLStoreActionDontCare permits that storing does not is leaving the contents
 * undefined, so keeping them is a superset of every store action Metal has. A pass whose
 * depth the next pass reads back therefore works whichever action it asked for -- and the
 * depth test inside one pass never depended on this at all.
 */
- (void)setColorStoreAction:(NSUInteger)action atIndex:(NSUInteger)index
{
	(void)action; (void)index;
}
- (void)setDepthStoreAction:(NSUInteger)action                 { (void)action; }
- (void)setStencilStoreAction:(NSUInteger)action               { (void)action; }
- (void)setColorStoreActionOptions:(NSUInteger)options atIndex:(NSUInteger)index
{
	(void)options; (void)index;
}
- (void)setDepthStoreActionOptions:(NSUInteger)options         { (void)options; }
- (void)setStencilStoreActionOptions:(NSUInteger)options       { (void)options; }

/* Residency: every allocation here is resident for its lifetime, so there is nothing to
 * make resident. */
/*
 * RESIDENCY, which on this driver is nothing to arrange, and that is worth saying rather
 * than implementing in silence.
 *
 * In Metal these calls exist because an argument buffer holds raw handles: the GPU reads
 * them, so the resources they name have to be made resident separately. Here every member
 * of every set is bound explicitly from the encoder's record (air_metal.h), so a resource
 * that is encoded is bound and a resource that is not encoded is a refusal at the draw --
 * there is no third state for residency to be about. What the application still owes is
 * what Metal makes it owe: keeping the resource alive, and this driver turns a resource
 * destroyed after it was encoded into a sentence rather than a read of freed memory.
 */
- (void)useResource:(id)resource usage:(NSUInteger)usage stages:(NSUInteger)stages
{
	(void)resource; (void)usage; (void)stages;
}
- (void)useResource:(id)resource usage:(NSUInteger)usage
{
	(void)resource; (void)usage;
	RW_ONCE("-useResource: is a no-op here: every member of an argument "
		"buffer is bound explicitly from what the encoder recorded, so there is no "
		"residency to arrange and no handle for the GPU to follow\n");
}
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(NSUInteger)usage
{
	(void)resources; (void)count; (void)usage;
}
- (void)useResources:(const id *)resources
	       count:(NSUInteger)count
	       usage:(NSUInteger)usage
	      stages:(NSUInteger)stages
{
	(void)resources; (void)count; (void)usage; (void)stages;
}
- (void)useHeap:(id)heap
{
	(void)heap;
	RW_ONCE("-useHeap: is a no-op here, for -useResource:'s reason: a heap of this driver "
		"accounts sizes but shares no memory, so there is no residency to arrange\n");
}
- (void)useHeap:(id)heap stages:(NSUInteger)stages             { (void)heap; (void)stages; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count     { (void)heaps; (void)count; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count stages:(NSUInteger)stages
{
	(void)heaps; (void)count; (void)stages;
}

/*
 * THE REST OF WHAT <MTLRenderCommandEncoder> AND <MTLRenderCommandEncoderSPI> REQUIRE.
 *
 * 125 + 34 required methods between them, read out of the cache rather than the runtime
 * (MTLRenderCommandEncoderSPI is declared in AGXMetalA11.bundle, so no process on this
 * phone has it; tools/metal/owes.py does the subtraction). 48 of them had no answer
 * anywhere in this chain before this section, and an answer is the difference between a
 * daemon that keeps running and one launchd restarts for ever.
 *
 * Each one either serves, or refuses and says so once. Nothing here claims.
 */

/* Served, by forwarding: Metal's own shorthands for what this encoder already does. */
- (void)setFragmentTexture:(id)texture
	   atTextureIndex:(NSUInteger)textureIndex
	     samplerState:(id)sampler
	   atSamplerIndex:(NSUInteger)samplerIndex
{
	[self setFragmentTexture:texture atIndex:textureIndex];
	[self setFragmentSamplerState:sampler atIndex:samplerIndex];
}
- (void)setFragmentSamplerStates:(const id *)samplers
		    lodMinClamps:(const float *)lodMin
		    lodMaxClamps:(const float *)lodMax
		       withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentSamplerState:samplers[i] lodMinClamp:lodMin[i]
				  lodMaxClamp:lodMax[i] atIndex:range.location + i];
	}
}
- (void)setVertexSamplerStates:(const id *)samplers
		  lodMinClamps:(const float *)lodMin
		  lodMaxClamps:(const float *)lodMax
		     withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexSamplerState:samplers[i] lodMinClamp:lodMin[i]
				lodMaxClamp:lodMax[i] atIndex:range.location + i];
	}
}
/* The SPI spelling of -setDepthClipMode:, which already says what it cannot do. */
- (void)setDepthClipModeSPI:(NSUInteger)mode { [self setDepthClipMode:mode]; }

/*
 * Served by construction, which is a different thing from ignored.
 *
 * A barrier and a fence both say "do not start this until that has finished". Everything
 * this driver submits goes to the kernel's single msm ring in the order it was committed,
 * and a command buffer's recorded work runs inside one -commit; there is no second queue
 * and no reordering, so the ordering a barrier asks for is already the only ordering there
 * is. If that ever stops being true -- a second ring, or work submitted from -endEncoding
 * -- these stop being correct, which is why it is written down here and not assumed.
 */
- (void)memoryBarrierWithScope:(NSUInteger)scope
		   afterStages:(NSUInteger)after
		  beforeStages:(NSUInteger)before
{
	(void)scope; (void)after; (void)before;
}
- (void)memoryBarrierWithResources:(const id *)resources
			     count:(NSUInteger)count
		       afterStages:(NSUInteger)after
		      beforeStages:(NSUInteger)before
{
	(void)resources; (void)count; (void)after; (void)before;
}
/* What a draw samples and the pass draws to is not a matter of order but of place: it is in the tile
 * buffer until the job ends. v3d ends the job before such a draw, asked or not (Mesa patch 0027). */
- (void)textureBarrier { }
- (void)updateFence:(id)fence afterStages:(NSUInteger)stages
{
	(void)fence; (void)stages;
}
- (void)waitForFence:(id)fence beforeStages:(NSUInteger)stages
{
	(void)fence; (void)stages;
}

/* Answers about this pass, and they are answers rather than placeholders: the attachments
 * are real textures in real memory (nothing memoryless), and there is no tile pipeline at
 * all, so there is no tile size to report. Zero is the only honest number for a feature
 * that does not exist -- a plausible 32x32 would be a claim, and the device already answers
 * no to every tile-shading query, so a caller that asks this has already been told. */
- (BOOL)isMemorylessRender { return NO; }
- (NSUInteger)tileWidth    { return 0; }
- (NSUInteger)tileHeight   { return 0; }

/* Refused, each with its name in the log once.
 *
 * Tessellation, in the forms the library cannot draw: it has no tessellator, so a patch is a
 * grid its post-tessellation vertex function is run over (rwa_render_patch_vertices), and a
 * patch draw it cannot make that way records nothing. Said out loud because a draw that
 * silently does nothing is the one failure this driver has already paid for twice
 * (docs/metal.md 10.21, 10.26). */
- (void)dtvNoTessellation
{
	RW_ONCE("this form of tessellation is not implemented; this patch draw records "
		"nothing\n");
}

/* A patch draw, as the library draws one: each patch an instance of a grid of triangles, the
 * first patch the base instance, so [[patch_id]] counts from patchStart. A patch index buffer
 * (which patch an instance is) and more than one instance of the patches are not drawn: both
 * would need the patch count in the shader to tell [[patch_id]] from [[instance_id]]. */
- (void)drawPatches:(NSUInteger)controlPoints
	 patchStart:(NSUInteger)start
	 patchCount:(NSUInteger)count
   patchIndexBuffer:(id)indexBuffer
patchIndexBufferOffset:(NSUInteger)offset
      instanceCount:(NSUInteger)instances
       baseInstance:(NSUInteger)baseInstance
{
	(void)controlPoints; (void)offset; (void)baseInstance;
	unsigned vertices = 0;

	if (mesa.render_patch_vertices != NULL && _pipeline != nil) {
		vertices = MESA(render_patch_vertices, [_pipeline render]);
	}
	if (vertices == 0) {
		RW_ONCE("a patch draw with a pipeline whose vertex function is not a "
			"post-tessellation one (or a library that draws no patches) records "
			"nothing\n");
		return;
	}
	if (indexBuffer != nil || instances > 1) {
		RW_ONCE("a patch draw with %s records nothing: the patches are drawn as "
			"instances, and that leaves no instance to tell apart\n",
			indexBuffer != nil ? "a patch index buffer" : "more than one instance");
		return;
	}
	if (count == 0) {
		return;
	}
	[self recordDraw:MTLPrimitiveTypeTriangle vertexStart:0 count:vertices indexBuffer:nil
	       indexType:0 indexOffset:0 baseVertex:0 instanceCount:count baseInstance:start];
}
- (void)drawPatches:(NSUInteger)controlPoints
   patchIndexBuffer:(id)indexBuffer
patchIndexBufferOffset:(NSUInteger)offset
     indirectBuffer:(id)indirectBuffer
indirectBufferOffset:(NSUInteger)indirectOffset
{
	(void)controlPoints; (void)indexBuffer; (void)offset; (void)indirectBuffer;
	(void)indirectOffset;
	[self dtvNoTessellation];
}
- (void)drawIndexedPatches:(NSUInteger)controlPoints
		patchStart:(NSUInteger)start
		patchCount:(NSUInteger)count
	  patchIndexBuffer:(id)indexBuffer
    patchIndexBufferOffset:(NSUInteger)offset
   controlPointIndexBuffer:(id)controlPointBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointOffset
	     instanceCount:(NSUInteger)instances
	      baseInstance:(NSUInteger)baseInstance
{
	/* The control-point index buffer says where a patch's control points are for a function
	 * that takes them through [[stage_in]], which the library refuses when it translates one;
	 * a function this library draws reads its control points itself (OpenSubdiv's, by
	 * [[patch_id]]), so for it this is -drawPatches:. */
	(void)controlPointBuffer; (void)controlPointOffset;
	[self drawPatches:controlPoints patchStart:start patchCount:count patchIndexBuffer:indexBuffer
	   patchIndexBufferOffset:offset instanceCount:instances baseInstance:baseInstance];
}
- (void)drawIndexedPatches:(NSUInteger)controlPoints
	  patchIndexBuffer:(id)indexBuffer
    patchIndexBufferOffset:(NSUInteger)offset
   controlPointIndexBuffer:(id)controlPointBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointOffset
	    indirectBuffer:(id)indirectBuffer
      indirectBufferOffset:(NSUInteger)indirectOffset
{
	(void)controlPoints; (void)indexBuffer; (void)offset; (void)controlPointBuffer;
	(void)controlPointOffset; (void)indirectBuffer; (void)indirectOffset;
	[self dtvNoTessellation];
}
/* The factors a tessellation kernel wrote, and their scale: taken and not read, every patch
 * being drawn at the library's one level (RWA_TESS_LEVEL). Said once, because an application
 * that varies them per patch gets the same subdivision everywhere. */
- (void)setTessellationFactorBuffer:(id)buffer
			     offset:(NSUInteger)offset
		     instanceStride:(NSUInteger)stride
{
	(void)buffer; (void)offset; (void)stride;
	RW_ONCE("tessellation factors are not read: every patch is drawn at one level\n");
}
- (void)setTessellationFactorScale:(float)scale
{
	(void)scale;
}

/* Indirect command buffers: a buffer of commands the GPU reads for itself. The device
 * answers no to every indirect-command-buffer query, so this is a path a correct caller
 * does not take; the draws in it would be lost silently if it did. */
- (void)dtvNoIndirectCommands
{
	RW_ONCE("indirect command buffers are not implemented; the commands in "
		"this one are not executed\n");
}
- (void)executeCommandsInBuffer:(id)buffer withRange:(NSRange)range
{
	(void)buffer; (void)range;
	[self dtvNoIndirectCommands];
}
- (void)executeCommandsInBuffer:(id)buffer
		 indirectBuffer:(id)indirectBuffer
	   indirectBufferOffset:(NSUInteger)offset
{
	(void)buffer; (void)indirectBuffer; (void)offset;
	[self dtvNoIndirectCommands];
}

/* Tile shading and imageblocks: a whole second pipeline kind (a tile function that runs over
 * the pass's imageblock), which this driver does not have. Every binding of it is refused
 * together, because one of them answering and the rest not would be worse than all of them
 * refusing: a tile dispatch would then run with half its bindings. */
- (void)dtvNoTileShading
{
	RW_ONCE("tile shading and imageblocks are not implemented; this tile "
		"binding or dispatch is dropped\n");
}
- (void)dispatchThreadsPerTile:(MTLSize)size
{
	(void)size;
	[self dtvNoTileShading];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length
			    offset:(NSUInteger)offset
			   atIndex:(NSUInteger)index
{
	(void)length; (void)offset; (void)index;
	[self dtvNoTileShading];
}
- (void)setTileBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)buffer; (void)offset; (void)index;
	[self dtvNoTileShading];
}
- (void)setTileBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)offset; (void)index;
	[self dtvNoTileShading];
}
- (void)setTileBuffers:(const id *)buffers
	       offsets:(const NSUInteger *)offsets
	     withRange:(NSRange)range
{
	(void)buffers; (void)offsets; (void)range;
	[self dtvNoTileShading];
}
- (void)setTileBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	(void)bytes; (void)length; (void)index;
	[self dtvNoTileShading];
}
- (void)setTileTexture:(id)texture atIndex:(NSUInteger)index
{
	(void)texture; (void)index;
	[self dtvNoTileShading];
}
- (void)setTileTextures:(const id *)textures withRange:(NSRange)range
{
	(void)textures; (void)range;
	[self dtvNoTileShading];
}
- (void)setTileSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	(void)sampler; (void)index;
	[self dtvNoTileShading];
}
- (void)setTileSamplerState:(id)sampler
		lodMinClamp:(float)lodMin
		lodMaxClamp:(float)lodMax
		    atIndex:(NSUInteger)index
{
	(void)sampler; (void)lodMin; (void)lodMax; (void)index;
	[self dtvNoTileShading];
}
- (void)setTileSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	(void)samplers; (void)range;
	[self dtvNoTileShading];
}
- (void)setTileSamplerStates:(const id *)samplers
		lodMinClamps:(const float *)lodMin
		lodMaxClamps:(const float *)lodMax
		   withRange:(NSRange)range
{
	(void)samplers; (void)lodMin; (void)lodMax; (void)range;
	[self dtvNoTileShading];
}

/* Function tables: pointers to shader functions, which an AIR module of ours never names
 * and the device answers no to (no ray tracing, no function pointers). A table bound here
 * would be a table a shader cannot call. */
- (void)dtvNoFunctionTables
{
	RW_ONCE("visible and intersection function tables are not implemented; "
		"this binding is dropped\n");
}
/* a visible function table is a buffer of handles (DtvMetalVisibleFunctionTable), bound at its
 * index as a buffer is; anything else is dropped as before */
- (void)setVertexVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	if ([table respondsToSelector:@selector(dtvBuffer)]) {
		[self setVertexBuffer:[table dtvBuffer] offset:0 atIndex:index];
		return;
	}
	[self dtvNoFunctionTables];
}
- (void)setVertexVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexVisibleFunctionTable:tables[i] atBufferIndex:range.location + i];
	}
}
- (void)setFragmentVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	if ([table respondsToSelector:@selector(dtvBuffer)]) {
		[self setFragmentBuffer:[table dtvBuffer] offset:0 atIndex:index];
		return;
	}
	[self dtvNoFunctionTables];
}
- (void)setFragmentVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentVisibleFunctionTable:tables[i] atBufferIndex:range.location + i];
	}
}
- (void)setTileVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self dtvNoFunctionTables];
}
- (void)setTileVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self dtvNoFunctionTables];
}
- (void)setVertexIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self dtvNoFunctionTables];
}
- (void)setVertexIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self dtvNoFunctionTables];
}
- (void)setFragmentIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self dtvNoFunctionTables];
}
- (void)setFragmentIntersectionFunctionTables:(const id *)tables
			      withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self dtvNoFunctionTables];
}
- (void)setTileIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self dtvNoFunctionTables];
}
- (void)setTileIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self dtvNoFunctionTables];
}

/* A line width other than 1 would change the picture, so it is said; the rasterizer this
 * driver drives has one width. */
- (void)setLineWidth:(float)width
{
	if (width != 1.0f) {
		RW_ONCE("a line width of %g is not implemented; lines are one "
			"pixel wide\n", (double)width);
	}
}

/* Vertex amplification: one vertex shader run writing several positions (what stereo
 * rendering uses). The device answers 1 to -supportsVertexAmplificationCount:, so the only
 * mode a correct caller sets is the one that amplifies nothing. */
- (void)setVertexAmplificationMode:(NSUInteger)mode value:(NSUInteger)value
{
	if (value > 1) {
		RW_ONCE("vertex amplification to %lu views is not implemented; "
			"this pass draws one\n", (unsigned long)value);
	}
	(void)mode;
}

/* Counter sampling: the device has no counter sets (every query answers nil or zero), so
 * there is no sample buffer this could write into. */
- (void)sampleCountersInBuffer:(id)buffer
		  atSampleIndex:(NSUInteger)index
		    withBarrier:(BOOL)barrier
{
	(void)buffer; (void)index; (void)barrier;
}

/*
 * MESH AND OBJECT STAGE BINDINGS, AND WHY THEY ARE HERE AT ALL.
 *
 * These 26 are not missing from the chain: _MTLCommandEncoder has an entry for every one of
 * them. Each entry is one of Apple's ABSTRACT methods -- a body that calls
 * doesNotRecognizeSelector: -- and that is the trap docs/metal.md 10.1 was written about:
 * `respondsToSelector:` answers YES, the method list lists it, and the abort when it is
 * called names the RECEIVER, so the log would read "-[DtvMetalRenderEncoder
 * setMeshTexture:atIndex:]: unrecognized selector" and send the next reader looking for a
 * method that is not the problem. An entry in a method table is not behaviour, and the only
 * way to tell these apart from working methods is to read the bodies out of the cache
 * (tools/metal/protometh.py --verdicts, which found exactly 28 of them under this driver's
 * classes: these, -commitWithDeadline: and -setThreadgroupPackingDisabled:).
 *
 * A mesh pipeline is two stages before the fragment one -- an object stage that decides how
 * much geometry to make and a mesh stage that makes it. This driver compiles a vertex and a
 * fragment function and nothing else, and the device answers no when asked whether mesh
 * shaders are supported, so there is no stage for any of this to bind to. They are refused
 * together for the same reason the tile bindings are: half of a stage's bindings arriving
 * would be worse than none.
 */
- (void)dtvNoMeshStages
{
	RW_ONCE("mesh and object shader stages are not implemented (the device "
		"answers no to them); this binding is dropped\n");
}
- (void)setObjectBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)buffer; (void)offset; (void)index;
	[self dtvNoMeshStages];
}
- (void)setObjectBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)offset; (void)index;
	[self dtvNoMeshStages];
}
- (void)setObjectBuffers:(const id *)buffers
		 offsets:(const NSUInteger *)offsets
	       withRange:(NSRange)range
{
	(void)buffers; (void)offsets; (void)range;
	[self dtvNoMeshStages];
}
- (void)setObjectBytes:(const void *)bytes
		length:(NSUInteger)length
	       atIndex:(NSUInteger)index
{
	(void)bytes; (void)length; (void)index;
	[self dtvNoMeshStages];
}
- (void)setObjectTexture:(id)texture atIndex:(NSUInteger)index
{
	(void)texture; (void)index;
	[self dtvNoMeshStages];
}
- (void)setObjectTextures:(const id *)textures withRange:(NSRange)range
{
	(void)textures; (void)range;
	[self dtvNoMeshStages];
}
- (void)setObjectSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	(void)sampler; (void)index;
	[self dtvNoMeshStages];
}
- (void)setObjectSamplerState:(id)sampler
		  lodMinClamp:(float)lodMin
		  lodMaxClamp:(float)lodMax
		      atIndex:(NSUInteger)index
{
	(void)sampler; (void)lodMin; (void)lodMax; (void)index;
	[self dtvNoMeshStages];
}
- (void)setObjectSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	(void)samplers; (void)range;
	[self dtvNoMeshStages];
}
- (void)setObjectSamplerStates:(const id *)samplers
		  lodMinClamps:(const float *)lodMin
		  lodMaxClamps:(const float *)lodMax
		     withRange:(NSRange)range
{
	(void)samplers; (void)lodMin; (void)lodMax; (void)range;
	[self dtvNoMeshStages];
}
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
	(void)length; (void)index;
	[self dtvNoMeshStages];
}
- (void)setObjectVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self dtvNoMeshStages];
}
- (void)setObjectVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self dtvNoMeshStages];
}
- (void)setObjectIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self dtvNoMeshStages];
}
- (void)setMeshBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)buffer; (void)offset; (void)index;
	[self dtvNoMeshStages];
}
- (void)setMeshBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)offset; (void)index;
	[self dtvNoMeshStages];
}
- (void)setMeshBuffers:(const id *)buffers
	       offsets:(const NSUInteger *)offsets
	     withRange:(NSRange)range
{
	(void)buffers; (void)offsets; (void)range;
	[self dtvNoMeshStages];
}
- (void)setMeshBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	(void)bytes; (void)length; (void)index;
	[self dtvNoMeshStages];
}
- (void)setMeshTexture:(id)texture atIndex:(NSUInteger)index
{
	(void)texture; (void)index;
	[self dtvNoMeshStages];
}
- (void)setMeshTextures:(const id *)textures withRange:(NSRange)range
{
	(void)textures; (void)range;
	[self dtvNoMeshStages];
}
- (void)setMeshSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	(void)sampler; (void)index;
	[self dtvNoMeshStages];
}
- (void)setMeshSamplerState:(id)sampler
		lodMinClamp:(float)lodMin
		lodMaxClamp:(float)lodMax
		    atIndex:(NSUInteger)index
{
	(void)sampler; (void)lodMin; (void)lodMax; (void)index;
	[self dtvNoMeshStages];
}
- (void)setMeshSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	(void)samplers; (void)range;
	[self dtvNoMeshStages];
}
- (void)setMeshSamplerStates:(const id *)samplers
		lodMinClamps:(const float *)lodMin
		lodMaxClamps:(const float *)lodMax
		   withRange:(NSRange)range
{
	(void)samplers; (void)lodMin; (void)lodMax; (void)range;
	[self dtvNoMeshStages];
}
- (void)setMeshVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self dtvNoMeshStages];
}
- (void)setMeshVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self dtvNoMeshStages];
}
- (void)setMeshIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self dtvNoMeshStages];
}
/*
 * The last four of the mesh group are OPTIONAL members of <MTLRenderCommandEncoderSPI>, and
 * optional is the worse case rather than the lighter one: an optional method is the one
 * Apple asks about with respondsToSelector: before sending it, and an abstract entry in
 * _MTLCommandEncoder makes that question answer YES. So the probe passes, the call goes
 * out, and the abort names our class for a method we were never asked to have. Overriding
 * them turns the yes into a yes that is true.
 */
- (void)setMeshIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self dtvNoMeshStages];
}
- (void)setObjectIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self dtvNoMeshStages];
}
- (void)setMeshAccelerationStructure:(id)structure atBufferIndex:(NSUInteger)index
{
	(void)structure; (void)index;
	[self dtvNoMeshStages];
}
- (void)setObjectAccelerationStructure:(id)structure atBufferIndex:(NSUInteger)index
{
	(void)structure; (void)index;
	[self dtvNoMeshStages];
}

/* A split handler is called when Metal splits one render pass into several submissions,
 * which this driver never does: a pass is one draw list and one submission. */
- (void)addSplitHandler:(void (^)(id, NSUInteger, NSUInteger))handler
{
	(void)handler;
	RW_ONCE("a render-pass split handler was installed; this driver never "
		"splits a pass, so it will not be called\n");
}

/*
 * Ending a pass is Apple's bookkeeping, and this override used to skip it.
 * `_MTLCommandEncoder` RETAINS the command buffer in -initWithCommandBuffer: -- the
 * designated initialiser this driver sends to super -- and releases it in exactly one place,
 * the tail of its own -endEncoding (0x181a1f4a8: `objc_release(_commandBuffer);
 * _commandBuffer = nil`). An override that does nothing leaves that ivar set, and Apple's
 * -dealloc checks it:
 *
 *   0x181a1e5f4  cbz x8, +124      ; _commandBuffer nil -> nothing to say
 *   0x181a1e610  MTLReportFailure(0, "-[_MTLCommandEncoder dealloc]", 131,
 *                                 @"Command encoder released without endEncoding")
 *
 * and MTLReportFailure here is an abort(). That is the whole of logs/214841-run.log: that
 * line 86 times and 43 aborts of backboardd, one every ten seconds, all from
 * CA::OGL::MetalContext::warmup_shaders -- which for each attachment combination it warms
 * opens a render encoder, ends it immediately, and pops the autorelease pool it made it in
 * (0x188476304, 0x188476308, then the pop whose return address is +1064). So every warmed
 * pass cost one abort. It also leaked a retain on every command buffer any encoder touched,
 * which is the quieter half of the same mistake.
 *
 * So the superclass is called, and what that runs for us is measured rather than hoped --
 * every step is Apple's own code, and the long middle of the function is skipped:
 *
 *   [_commandBuffer executeSynchronizationNotifications:1]   real; our list is empty
 *   [_commandBuffer setCurrentCommandEncoder:nil]            real; an ivar write
 *   _isProgressTrackingEncoder is 0, so no short cut through, and then
 *   [_commandBuffer errorOptions] with bit 0 clear jumps straight to the tail
 *   objc_release(_commandBuffer); _commandBuffer = nil
 *
 * Calling it twice is safe: the second time every message goes to a nil ivar and the release
 * is a release of nil. The one branch not taken is framework-assisted error tracking
 * (`errorOptions` bit 0, MTLCommandBufferErrorOptionEncoderExecutionStatus): it would build
 * an `_MTLCommandBufferEncoderInfo` and ask this encoder -getDriverUniqueID, which is a
 * one-instruction forward to -globalTraceObjectID. Nothing here turns that option on, and if
 * something ever does, that selector is where to look.
 *
 * What this deliberately does NOT do is seal the encoder. Metal calls encoding after
 * -endEncoding undefined, and this driver would still record it; refusing that is separate
 * work and nothing has asked for it.
 */
- (void)endEncoding
{
	/* a pass that drew nothing still clears what it said it clears */
	if (!_drew && !_planesLost && (_clearMask != 0 || _clearsDepth || _clearsStencil)) {
		DtvMetalWork *work = [[DtvMetalWork alloc] init];

		work->clearOnly = YES;
		work->colorCount = _colorCount;
		for (unsigned i = 0; i < _colorCount; i++) {
			work->color[i] = _color[i];
			work->colorLevel[i] = _colorLevel[i];
			work->colorSlice[i] = _colorSlice[i];
		}
		work->clearMask = _clearMask;
		memcpy(work->clearColor, _clearColor, sizeof(work->clearColor));
		work->depth = _depth;
		work->clearDepth = _clearDepth;
		work->clearStencil = _clearStencil;
		work->clearsDepth = _clearsDepth;
		work->clearsStencil = _clearsStencil;
		work->visibilityPass = _visibilityPass;
		[_commandBuffer recordWork:work];
		[work release];
		_clearMask = 0;
		_clearsDepth = _clearsStencil = NO;
	}
	[self dtvFlushVisibilityPlace];
	for (unsigned i = 0; i < _colorCount && i < 8; i++) {
		id from = _color[i], to = _resolveTo[i];

		if (from == nil || to == nil) {
			[to release];
			_resolveTo[i] = nil;
			continue;
		}
		DtvMetalWork *w = [[DtvMetalWork alloc] init];
		unsigned fw = (unsigned)MAX([from width] >> _colorLevel[i], 1ul);
		unsigned fh = (unsigned)MAX([from height] >> _colorLevel[i], 1ul);
		unsigned tw = (unsigned)MAX([to width] >> _resolveLevel[i], 1ul);
		unsigned th = (unsigned)MAX([to height] >> _resolveLevel[i], 1ul);

		w->blit = RW_BLIT_TEXTURE;
		w->blitFrom = from;
		w->blitTo = to;
		w->fromSlice = _colorSlice[i];
		w->fromLevel = _colorLevel[i];
		w->blitSize[0] = MIN(fw, tw);
		w->blitSize[1] = MIN(fh, th);
		w->blitSize[2] = 1;
		w->toSlice = _resolveSlice[i];
		w->toLevel = _resolveLevel[i];
		[_commandBuffer recordWork:w];
		[w release];
		[to release];
		_resolveTo[i] = nil;
	}
	if (_anyPlanes) {
		[self dtvStorePlanes];
	}
	if (_depthView != nil) {   /* (the works that draw into it retain it) */
		_depth = nil;
		[_depthView release];
		_depthView = nil;
	}
	[_visibilityBuffer release];
	_visibilityBuffer = nil;
	[self dtvLetGo];
	[super endEncoding];
}

- (void)dtvLetGo
{
	rw_let_go((id *)&_pipeline, 1);
	rw_let_go(&_depthStencilState, 1);
	rw_let_go(_vertexBuffers, RW_MAX_BUFFERS);
	rw_let_go(_fragmentBuffers, RW_MAX_BUFFERS);
	rw_let_go(_fragmentTextures, RW_MAX_BUFFERS);
	rw_let_go(_fragmentSamplers, RW_MAX_BUFFERS);
	rw_let_go(_held, 9);
}

- (void)dealloc
{
	[_visibilityBuffer release];
	_visibilityBuffer = nil;
	[self dtvLetGo];
	[super dealloc];
}

@end

/*
 * MTLBlitCommandEncoder. The window server copies with it -- the frame behind a frosted-glass layer into a texture of
 * its own, to downsample and blur -- and for as long as the command buffer answered nil every one of those copies was
 * a message to nil: the materials were dark bands with debris in them. Each copy is recorded and run at the commit in
 * its place (rw_run_blit, the compiler library's rwa_texture_copy and the rest). What MTLBlitCommandEncoder has that is
 * not here is answered by +resolveInstanceMethod: below, said once by name, rather than aborting the caller.
 */
@implementation DtvMetalBlitEncoder {
	DtvMetalCommandBuffer *_commandBuffer;   /* not retained: it owns the encoder's life */
}

- (instancetype)initWithDtvCommandBuffer:(DtvMetalCommandBuffer *)commandBuffer
{
	self = [super initWithCommandBuffer:commandBuffer];
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	return self;
}

- (id)device { return [_commandBuffer device]; }

- (void)record:(DtvMetalWork *)work
{
	[_commandBuffer recordWork:work];
	[work release];
}

- (void)copyFromTexture:(id)source sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
	   sourceOrigin:(MTLOrigin)sourceOrigin sourceSize:(MTLSize)sourceSize toTexture:(id)destination
       destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin
{
	DtvMetalWork *w = [[DtvMetalWork alloc] init];

	w->blit = RW_BLIT_TEXTURE;
	w->blitFrom = source;
	w->blitTo = destination;
	w->fromSlice = (unsigned)sourceSlice;
	w->fromLevel = (unsigned)sourceLevel;
	w->fromOrigin[0] = (unsigned)sourceOrigin.x;
	w->fromOrigin[1] = (unsigned)sourceOrigin.y;
	w->fromOrigin[2] = (unsigned)sourceOrigin.z;
	w->blitSize[0] = (unsigned)sourceSize.width;
	w->blitSize[1] = (unsigned)sourceSize.height;
	w->blitSize[2] = (unsigned)sourceSize.depth;
	w->toSlice = (unsigned)destinationSlice;
	w->toLevel = (unsigned)destinationLevel;
	w->toOrigin[0] = (unsigned)destinationOrigin.x;
	w->toOrigin[1] = (unsigned)destinationOrigin.y;
	w->toOrigin[2] = (unsigned)destinationOrigin.z;
	[self record:w];
}

- (void)copyFromTexture:(id)source sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
	   sourceOrigin:(MTLOrigin)sourceOrigin sourceSize:(MTLSize)sourceSize toTexture:(id)destination
       destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin options:(NSUInteger)options
{
	(void)options;   /* as in Apple's driver: a depth and stencil texture gives both, whatever they name */
	[self copyFromTexture:source sourceSlice:sourceSlice sourceLevel:sourceLevel sourceOrigin:sourceOrigin
		   sourceSize:sourceSize toTexture:destination destinationSlice:destinationSlice
	     destinationLevel:destinationLevel destinationOrigin:destinationOrigin];
}

- (void)copyFromTexture:(id)source sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
	      toTexture:(id)destination destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel sliceCount:(NSUInteger)sliceCount
	     levelCount:(NSUInteger)levelCount
{
	for (NSUInteger l = 0; l < levelCount; l++) {
		NSUInteger w = MAX([source width] >> (sourceLevel + l), 1u), h = MAX([source height] >> (sourceLevel + l), 1u);

		for (NSUInteger sl = 0; sl < sliceCount; sl++) {
			[self copyFromTexture:source sourceSlice:sourceSlice + sl sourceLevel:sourceLevel + l
				 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1) toTexture:destination
			     destinationSlice:destinationSlice + sl destinationLevel:destinationLevel + l
			    destinationOrigin:MTLOriginMake(0, 0, 0)];
		}
	}
}

- (void)copyFromTexture:(id)source toTexture:(id)destination
{
	NSUInteger levels = MIN([source mipmapLevelCount], [destination mipmapLevelCount]);
	NSUInteger slices = MIN(MAX([source arrayLength], 1u) * [source numFaces],
				MAX([destination arrayLength], 1u) * [destination numFaces]);

	[self copyFromTexture:source sourceSlice:0 sourceLevel:0 toTexture:destination destinationSlice:0
	     destinationLevel:0 sliceCount:slices levelCount:MAX(levels, 1u)];
}

- (void)copyFromBuffer:(id)source sourceOffset:(NSUInteger)sourceOffset toBuffer:(id)destination
     destinationOffset:(NSUInteger)destinationOffset size:(NSUInteger)size
{
	DtvMetalWork *w = [[DtvMetalWork alloc] init];

	w->blit = RW_BLIT_BUFFER;
	w->blitFrom = source;
	w->blitTo = destination;
	w->fromOffset = sourceOffset;
	w->toOffset = destinationOffset;
	w->blitBytes = size;
	[self record:w];
}

- (void)fillBuffer:(id)buffer range:(NSRange)range value:(uint8_t)value
{
	DtvMetalWork *w = [[DtvMetalWork alloc] init];

	w->blit = RW_BLIT_FILL;
	w->blitTo = buffer;
	w->toOffset = range.location;
	w->blitBytes = range.length;
	w->fillValue = value;
	[self record:w];
}

- (void)copyFromBuffer:(id)source sourceOffset:(NSUInteger)sourceOffset sourceBytesPerRow:(NSUInteger)bytesPerRow
    sourceBytesPerImage:(NSUInteger)bytesPerImage sourceSize:(MTLSize)size toTexture:(id)destination
       destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin
{
	[self copyFromBuffer:source sourceOffset:sourceOffset sourceBytesPerRow:bytesPerRow sourceBytesPerImage:bytesPerImage
		  sourceSize:size toTexture:destination destinationSlice:slice destinationLevel:level
	   destinationOrigin:origin options:MTLBlitOptionNone];
}

- (void)copyFromBuffer:(id)source sourceOffset:(NSUInteger)sourceOffset sourceBytesPerRow:(NSUInteger)bytesPerRow
    sourceBytesPerImage:(NSUInteger)bytesPerImage sourceSize:(MTLSize)size toTexture:(id)destination
       destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin
		options:(NSUInteger)options
{
	DtvMetalWork *w = [[DtvMetalWork alloc] init];

	w->blit = RW_BLIT_TO_TEXTURE;
	w->blitFrom = source;
	w->blitTo = destination;
	w->fromOffset = sourceOffset;
	w->bytesPerRow = bytesPerRow;
	w->bytesPerImage = bytesPerImage;
	w->blitSize[0] = (unsigned)size.width;
	w->blitSize[1] = (unsigned)size.height;
	w->blitSize[2] = (unsigned)size.depth;
	w->toSlice = (unsigned)slice;
	w->toLevel = (unsigned)level;
	w->toOrigin[0] = (unsigned)origin.x;
	w->toOrigin[1] = (unsigned)origin.y;
	w->toOrigin[2] = (unsigned)origin.z;
	w->blitOptions = (unsigned)options;
	[self record:w];
}

- (void)copyFromTexture:(id)source sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
	   sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id)destination
      destinationOffset:(NSUInteger)offset destinationBytesPerRow:(NSUInteger)bytesPerRow
destinationBytesPerImage:(NSUInteger)bytesPerImage
{
	[self copyFromTexture:source sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:size
		     toBuffer:destination destinationOffset:offset destinationBytesPerRow:bytesPerRow
	     destinationBytesPerImage:bytesPerImage options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id)source sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
	   sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id)destination
      destinationOffset:(NSUInteger)offset destinationBytesPerRow:(NSUInteger)bytesPerRow
destinationBytesPerImage:(NSUInteger)bytesPerImage options:(NSUInteger)options
{
	DtvMetalWork *w = [[DtvMetalWork alloc] init];

	w->blit = RW_BLIT_TO_BUFFER;
	w->blitFrom = source;
	w->blitTo = destination;
	w->fromSlice = (unsigned)slice;
	w->fromLevel = (unsigned)level;
	w->fromOrigin[0] = (unsigned)origin.x;
	w->fromOrigin[1] = (unsigned)origin.y;
	w->fromOrigin[2] = (unsigned)origin.z;
	w->blitSize[0] = (unsigned)size.width;
	w->blitSize[1] = (unsigned)size.height;
	w->blitSize[2] = (unsigned)size.depth;
	w->toOffset = offset;
	w->bytesPerRow = bytesPerRow;
	w->bytesPerImage = bytesPerImage;
	w->blitOptions = (unsigned)options;
	[self record:w];
}

- (void)generateMipmapsForTexture:(id)texture
{
	DtvMetalWork *w = [[DtvMetalWork alloc] init];

	w->blit = RW_BLIT_MIPMAPS;
	w->blitTo = texture;
	[self record:w];
}

/* one ring, work in order, memory shared with the processor: these have nothing to do */
- (void)synchronizeResource:(id)resource { (void)resource; }
- (void)synchronizeTexture:(id)texture slice:(NSUInteger)slice level:(NSUInteger)level
{
	(void)texture; (void)slice; (void)level;
}
- (void)optimizeContentsForGPUAccess:(id)texture { (void)texture; }
- (void)optimizeContentsForCPUAccess:(id)texture { (void)texture; }
- (void)updateFence:(id)fence { (void)fence; }
- (void)waitForFence:(id)fence { (void)fence; }

/* anything else MTLBlitCommandEncoder has: answered with nothing, and said once by name */
static id
rw_blit_unknown(id self, SEL sel, ...)
{
	(void)self;
	rw_print("blit encoder: -%s is not done here; it is skipped\n", sel_getName(sel));
	return nil;
}

+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	const char *name = sel_getName(sel);

	if (strstr(name, "copy") != NULL || strstr(name, "fill") != NULL || strstr(name, "Mipmap") != NULL ||
	    strstr(name, "optimize") != NULL || strstr(name, "reset") != NULL || strstr(name, "Counter") != NULL) {
		class_addMethod(self, sel, (IMP)rw_blit_unknown, "@@:");
		return YES;
	}
	return [super resolveInstanceMethod:sel];
}

- (void)endEncoding
{
	[super endEncoding];
}

@end

@implementation DtvMetalComputeEncoder {
	DtvMetalCommandBuffer *_commandBuffer;   /* not retained: it owns the encoder's life */
	DtvMetalComputePipeline *_pipeline;
	id _buffers[RW_MAX_BUFFERS];
	NSUInteger _offsets[RW_MAX_BUFFERS];
	id _textures[RW_MAX_BUFFERS];
	id _samplers[RW_MAX_BUFFERS];
	unsigned _highest, _highestTexture, _highestSampler;
	unsigned _threadgroupBytes[32];
	BOOL _complained;
	id _indirect;                   /* the next dispatch's grid is here (an indirect dispatch) */
	NSUInteger _indirectOffset;
}

- (instancetype)initWithDtvCommandBuffer:(DtvMetalCommandBuffer *)commandBuffer
{
	/* the initialiser IOGPUMetalCommandEncoder sends to super (0x1ec171d14 -> 0x181a1ee6c) */
	self = [super initWithCommandBuffer:commandBuffer];
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	return self;
}

- (id)device { return [_commandBuffer device]; }

- (void)dtvLetGo
{
	rw_let_go((id *)&_pipeline, 1);
	rw_let_go(_buffers, RW_MAX_BUFFERS);
	rw_let_go(_textures, RW_MAX_BUFFERS);
	rw_let_go(_samplers, RW_MAX_BUFFERS);
}

- (void)dealloc
{
	[self dtvLetGo];
	[super dealloc];
}

- (void)setComputePipelineState:(id)state
{
	rw_keep((id *)&_pipeline, state);
}

- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("buffer index %lu is past this driver's %d\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		return;
	}
	/* The offset is RECORDED and judged at the dispatch, as the render encoder's is.
	 * An argument buffer is bound through this call with an offset of its own -- which
	 * encoding in that buffer to read -- and a plain buffer argument with one is an
	 * application packing several blocks into an allocation, which is served: the
	 * library takes a `constant` binding at any offset (uploading the block when the
	 * GPU cannot fetch from that offset) and refuses a `device` one the GPU cannot
	 * fetch from, by name, where the shader's own address space is in hand. */
	rw_keep(&_buffers[index], buffer);
	_offsets[index] = offset;
	if (index + 1 > _highest) {
		_highest = (unsigned)index + 1;
	}
}

- (void)setTexture:(id)texture atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("texture index %lu is past this driver's %d\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		return;
	}
	rw_keep(&_textures[index], rw_ycbcr_sampled(texture, _commandBuffer));
	if (index + 1 > _highestTexture) {
		_highestTexture = (unsigned)index + 1;
	}
}

- (void)setTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setTexture:textures[i] atIndex:range.location + i];
	}
}

- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("sampler index %lu is past this driver's %d\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		return;
	}
	rw_keep(&_samplers[index], sampler);
	if (index + 1 > _highestSampler) {
		_highestSampler = (unsigned)index + 1;
	}
}

/* Metal lets a binding narrow the sampler's lod range. The compiler library takes the range
 * when the sampler is made, so honouring it here would need a second sampler object; until
 * it does, saying nothing would silently sample the wrong level. */
- (void)setSamplerState:(id)sampler
	    lodMinClamp:(float)lodMin
	    lodMaxClamp:(float)lodMax
		atIndex:(NSUInteger)index
{
	if (!_complained && (lodMin != 0.0f || lodMax < 1000.0f)) {
		rw_print("a per-binding lod clamp (%g..%g) is not implemented; the "
		         "sampler's own range is used instead\n", (double)lodMin, (double)lodMax);
		_complained = YES;
	}
	[self setSamplerState:sampler atIndex:index];
}

- (void)setSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setSamplerState:samplers[i] atIndex:range.location + i];
	}
}

/* Metal's own shorthand for small constant data; it is a buffer here, because that is what
 * the shader's binding is. */
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger offset = 0;
	id buffer = [(DtvMetalDevice *)[self device] dtvBufferForBytes:bytes length:length offset:&offset];

	if (buffer != nil) {
		[self setBuffer:buffer offset:offset atIndex:index];
	}
}

- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)size
{
	[self dtvDispatch:groups size:size threads:(MTLSize){ 0, 0, 0 }];
}

/* Both dispatches: `threads` zero for whole groups, or the count -dispatchThreads: asked for,
 * which the library runs with the last groups partial (rwa_grid_threads). */
- (void)dtvDispatch:(MTLSize)groups size:(MTLSize)size threads:(MTLSize)threads
{
	DtvMetalWork *work = [[DtvMetalWork alloc] init];

	if (_pipeline == nil || _complained) {
		rw_print("this dispatch has %s and is dropped\n",
		         _pipeline == nil ? "no pipeline state" : "a binding this driver refused");
		[work release];
		return;
	}
	work->pipeline = _pipeline;
	work->count = _highest;
	work->textureCount = _highestTexture;
	work->samplerCount = _highestSampler;
	for (unsigned i = 0; i < _highest; i++) {
		work->buffers[i] = _buffers[i];
		work->bufferOffsets[i] = (size_t)_offsets[i];
	}
	for (unsigned i = 0; i < _highestTexture; i++) {
		work->textures[i] = _textures[i];
	}
	for (unsigned i = 0; i < _highestSampler; i++) {
		work->samplers[i] = _samplers[i];
	}
	memcpy(work->threadgroupBytes, _threadgroupBytes, sizeof(_threadgroupBytes));
	work->groups[0] = (unsigned)groups.width;
	work->groups[1] = (unsigned)groups.height;
	work->groups[2] = (unsigned)groups.depth;
	work->size[0] = (unsigned)size.width;
	work->size[1] = (unsigned)size.height;
	work->size[2] = (unsigned)size.depth;
	work->threads[0] = (unsigned)threads.width;
	work->threads[1] = (unsigned)threads.height;
	work->threads[2] = (unsigned)threads.depth;
	work->indirectBuffer = _indirect;
	work->indirectOffset = (size_t)_indirectOffset;
	[_commandBuffer recordWork:work];
	[work release];
}

/* Metal counts threads here and threadgroups above. A count the groups do not divide runs
 * with the last groups partial -- Metal's non-uniform threadgroups, which the library has as
 * a variant of the kernel guarded on the count (rwa_grid_threads); a library without it
 * cannot, and then the dispatch is refused rather than rounded, because rounding runs threads
 * the application did not ask for. */
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)size
{
	MTLSize groups;

	if (size.width == 0 || size.height == 0 || size.depth == 0) {
		rw_print("a dispatch of threads in groups of %lux%lux%lu has no threads in a "
		         "group\n", (unsigned long)size.width, (unsigned long)size.height,
		         (unsigned long)size.depth);
		return;
	}
	groups.width = (threads.width + size.width - 1) / size.width;
	groups.height = (threads.height + size.height - 1) / size.height;
	groups.depth = (threads.depth + size.depth - 1) / size.depth;
	BOOL whole = threads.width % size.width == 0 && threads.height % size.height == 0 &&
		     threads.depth % size.depth == 0;

	if (!whole && mesa.grid_threads == NULL) {
		rw_print("%lux%lux%lu threads do not divide into groups of "
		         "%lux%lux%lu, and this compiler library has no partial groups\n",
		         (unsigned long)threads.width, (unsigned long)threads.height,
		         (unsigned long)threads.depth, (unsigned long)size.width,
		         (unsigned long)size.height, (unsigned long)size.depth);
		return;
	}
	[self dtvDispatch:groups size:size threads:whole ? (MTLSize){ 0, 0, 0 } : threads];
}

- (void)useResource:(id)resource usage:(NSUInteger)usage { (void)resource; (void)usage; }
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(NSUInteger)usage
{
	(void)resources; (void)count; (void)usage;
}
- (void)memoryBarrierWithScope:(NSUInteger)scope { (void)scope; }
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
	/* any index: buffer n starts where 0..n-1 end, so the library compiles a kernel with
	 * more than one from all their lengths (rwa_threadgroup_memory_at) */
	if (index < 32) {
		_threadgroupBytes[index] = (unsigned)length;
	} else {
		rw_print("a threadgroup buffer at index %lu; Metal has 31\n", (unsigned long)index);
	}
}

/*
 * THE REST OF WHAT <MTLComputeCommandEncoder> AND <MTLComputeCommandEncoderSPI> REQUIRE:
 * 20 methods that had no answer in this chain, each of which was an abort waiting for the
 * first daemon to encode a kernel. Counted by tools/metal/owes.py off the cache, because
 * MTLComputeCommandEncoderSPI is declared in AGXMetalA11.bundle and is in no process here.
 */

/* Served, by forwarding to the singular form -- which is where this driver's refusal of a
 * non-zero buffer offset already lives, so a plural bind inherits it instead of slipping
 * past it. */
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("buffer index %lu is past this driver's %d\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		return;
	}
	/* Metal's rule is that this moves a buffer that is already bound at that index, so
	 * with nothing bound there is nothing to move -- and binding nil here would add an
	 * empty slot to the dispatch's count and make it complain about a buffer nobody
	 * asked for. */
	if (_buffers[index] != nil) {
		[self setBuffer:_buffers[index] offset:offset atIndex:index];
	}
}
- (void)setBuffers:(const id *)buffers
	   offsets:(const NSUInteger *)offsets
	 withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}
- (void)setSamplerStates:(const id *)samplers
	    lodMinClamps:(const float *)lodMin
	    lodMaxClamps:(const float *)lodMax
	       withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setSamplerState:samplers[i] lodMinClamp:lodMin[i]
			  lodMaxClamp:lodMax[i] atIndex:range.location + i];
	}
}

/* Served by construction: one ring, one submission per command buffer, in commit order, so
 * the ordering a barrier or a fence asks for is the only ordering there is. Residency is
 * the same answer as on the render encoder: every allocation is resident for its lifetime. */
- (void)memoryBarrierWithResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
}
- (void)updateFence:(id)fence  { (void)fence; }
- (void)waitForFence:(id)fence { (void)fence; }
- (void)useHeap:(id)heap       { (void)heap; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count { (void)heaps; (void)count; }
- (void)sampleCountersInBuffer:(id)buffer
		  atSampleIndex:(NSUInteger)index
		    withBarrier:(BOOL)barrier
{
	(void)buffer; (void)index; (void)barrier;   /* the device has no counter sets */
}

/* Declined: there is no debug information for a kernel of ours. nil is what Metal's own
 * driver returns when a pipeline was not built with it, so the caller has this path. */
- (id)newKernelDebugInfo { return nil; }

/* An indirect dispatch: its grid is read out of the buffer when the dispatch runs, the work
 * before it having been waited for (rw_resolve_indirect_dispatch). Declined below, each saying its
 * name once: the indirect command buffers, which are commands and not a grid. */
- (void)dispatchThreadgroupsWithIndirectBuffer:(id)buffer
			  indirectBufferOffset:(NSUInteger)offset
			 threadsPerThreadgroup:(MTLSize)size
{
	if (![buffer isKindOfClass:[DtvMetalBuffer class]]) {
		rw_print("an indirect dispatch's grid is in a %s and not one of our buffers, and "
		         "this dispatch is dropped\n",
		         buffer ? class_getName(object_getClass(buffer)) : "nil");
		return;
	}
	_indirect = buffer;
	_indirectOffset = offset;
	[self dtvDispatch:(MTLSize){ 1, 1, 1 } size:size threads:(MTLSize){ 0, 0, 0 }];
	_indirect = nil;
}
- (void)executeCommandsInBuffer:(id)buffer withRange:(NSRange)range
{
	(void)buffer; (void)range;
	RW_ONCE("indirect command buffers are not implemented; the commands in "
		"this one are not executed\n");
}
- (void)executeCommandsInBuffer:(id)buffer
		 indirectBuffer:(id)indirectBuffer
	   indirectBufferOffset:(NSUInteger)offset
{
	(void)buffer; (void)indirectBuffer; (void)offset;
	RW_ONCE("indirect command buffers are not implemented; the commands in "
		"this one are not executed\n");
}
/* The stage-in region is for a kernel whose arguments arrive as [[stage_in]] -- the
 * non-uniform-grid feature. Nothing in the AIR this driver compiles declares one. */
- (void)dtvNoStageIn
{
	RW_ONCE("a kernel stage-in region is not implemented; the dispatch "
		"covers the whole grid it was given\n");
}
- (void)setStageInRegion:(MTLRegion)region
{
	(void)region;
	[self dtvNoStageIn];
}
- (void)setStageInRegionWithIndirectBuffer:(id)buffer
		      indirectBufferOffset:(NSUInteger)offset
{
	(void)buffer; (void)offset;
	[self dtvNoStageIn];
}
/* A kernel's explicit imageblock is a pixel per thread of the group's x by y (the library's,
 * nir_air.h): a block of another size than the group is not kept, and is said once. */
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height
{
	(void)width; (void)height;
	RW_ONCE("an imageblock of %lux%lu was asked for; a kernel's imageblock here is the size "
		"of its threadgroup, whatever this says\n", (unsigned long)width,
		(unsigned long)height);
}
/* An entry for this exists in _MTLCommandEncoder and it is one of Apple's abstract ones
 * (tools/metal/protometh.py --verdicts), so inheriting it is an abort rather than a
 * default. It is a hint about how the hardware packs threadgroups together; the compiler
 * library decides that for itself and there is nothing here to turn off. */
- (void)setThreadgroupPackingDisabled:(BOOL)disabled { (void)disabled; }

- (void)dtvNoFunctionTables
{
	RW_ONCE("visible and intersection function tables are not implemented; "
		"this binding is dropped\n");
}
/* a visible function table is a buffer of handles (DtvMetalVisibleFunctionTable), bound at its
 * index as a buffer is (CoreImage's ubershader); anything else is dropped as before */
- (void)setVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	if ([table respondsToSelector:@selector(dtvBuffer)]) {
		[self setBuffer:[table dtvBuffer] offset:0 atIndex:index];
		return;
	}
	[self dtvNoFunctionTables];
}
- (void)setVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVisibleFunctionTable:tables[i] atBufferIndex:range.location + i];
	}
}
- (void)setIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self dtvNoFunctionTables];
}
- (void)setIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self dtvNoFunctionTables];
}

/* The same as the render encoder's, for the same measured reason: the superclass retains the
 * command buffer in the initialiser and releases it only here, and its -dealloc aborts on an
 * encoder released without this. Nothing has deallocated a compute encoder of ours on the
 * phone yet -- the one that aborted 43 times was the render one, out of warmup_shaders -- so
 * this half is the same fix made before it is measured, not after. */
- (void)endEncoding
{
	[self dtvLetGo];
	[super endEncoding];
}

@end

/*
 * ---------------------------------------------------------------------------------------
 * MTLArgumentEncoder, which on this driver is a RECORDER and not a writer.
 *
 * Metal's encoder writes one 8-byte handle per member into a plain buffer, and those
 * handles are an Apple GPU's descriptors: a Gallium driver, which binds by index, cannot
 * read them. It also does not need to -- the AIR frontend resolves every member of every
 * set to a binding while translating (docs/air.md 8.2) -- so each -setBuffer:atIndex:
 * here RECORDS (resource, Metal id) against (the destination buffer, the destination
 * offset) in the compiler library, and the draw binds every member the pipeline's shaders
 * declare from those records. The buffer's contents are never read, and an argument
 * buffer the application filled by any other means is REFUSED BY NAME at the draw.
 *
 * Two things are deliberate about this object:
 *
 *   - IT HOLDS NO RECORDS ITSELF. Its state is (buffer, offset), and the records live
 *     with the destination buffer in the library, because that is what Metal's own object
 *     model allows: one buffer holds several encodings at several offsets, each reused
 *     across many draws, and an application may release the encoder and go on drawing
 *     with what it encoded.
 *   - -setArgumentBuffer:offset: DOES NOT CLEAR the encoding at that offset, which is
 *     Metal's behaviour: the bytes an earlier encoding wrote there are still there, so a
 *     second encoding that sets three of five members leaves the other two as they were.
 *
 * The layout comes from the module (`air.indirect_buffer`), so `encodedLength` and
 * `alignment` are Apple's own numbers -- 8 bytes per member the set declares and 8 --
 * which matters because the application allocates its buffer from them and then encodes
 * at multiples of them.
 */
@implementation DtvMetalArgumentEncoder {
	DtvMetalDevice *_owner;         /* not retained: the device owns everything here */
	NSString *_label;
	struct rwa_argbuf_layout _layout;
	BOOL _fromModule;                   /* the layout came from a shader, not descriptors */
	DtvMetalBuffer *_destination;   /* what -setArgumentBuffer:offset: named */
	NSUInteger _offset;
	BOOL _complained;
}

/* Conformance declared at runtime, as the device's MTLDeviceSPI is and for the same
 * reason: an application (or Metal's own validation) may ask conformsToProtocol: before
 * it sends anything, and the protocol is only in the process once Metal is. Every method
 * it requires is answered below -- some of them by declining out loud, which is an answer
 * and not an absence. */
+ (void)load
{
	Protocol *p = objc_getProtocol("MTLArgumentEncoder");

	if (p != NULL && !class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
		rw_print("class_addProtocol(MTLArgumentEncoder) refused\n");
	}
}

- (instancetype)initWithDtvDevice:(DtvMetalDevice *)device
			       layout:(const struct rwa_argbuf_layout *)layout
			   fromModule:(BOOL)fromModule
{
	self = [super init];
	if (self == nil) {
		return nil;
	}
	_owner = device;
	_layout = *layout;
	_fromModule = fromModule;
	return self;
}

- (void)dealloc
{
	[_label release];
	[_destination release];
	[super dealloc];
}

- (id)device       { return _owner; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label
{
	[_label release];
	_label = [label copy];
}

/* The two numbers an application allocates from, and they are the module's own: 8 bytes
 * per member the set declares, used by this shader or not (air_metal.h). A length of ours
 * that was too small would have the application overlapping its own encodings. */
- (NSUInteger)encodedLength { return _layout.encoded_length; }
- (NSUInteger)alignment     { return _layout.alignment; }

/* Not part of MTLArgumentEncoder: what this encoder is for, so a test can read back the
 * mapping between Metal's [[id(n)]] and the index the GPU is programmed with instead of
 * trusting it. Metal's own pipeline reflection would report the same thing. */
- (NSUInteger)dtvMemberCount { return _layout.member_count; }
- (NSUInteger)dtvMetalIndex  { return _layout.metal_index; }
- (BOOL)dtvMember:(NSUInteger)i id:(NSUInteger *)mid kind:(NSUInteger *)kind
		index:(NSUInteger *)index
{
	if (i >= _layout.member_count) {
		return NO;
	}
	if (mid != NULL) {
		*mid = _layout.members[i].id;
	}
	if (kind != NULL) {
		*kind = _layout.members[i].kind;
	}
	if (index != NULL) {
		*index = _layout.members[i].index;
	}
	return YES;
}

/*
 * The destination. Metal checks the offset against the buffer's length and the encoder's
 * alignment, and so does this -- an application that encodes at an unaligned offset has
 * allocated its buffer from something other than -encodedLength, and every record made
 * afterwards would be keyed by an offset the draw will never look up.
 */
- (void)setArgumentBuffer:(id)buffer offset:(NSUInteger)offset
{
	if (buffer != nil && ![buffer isKindOfClass:[DtvMetalBuffer class]]) {
		rw_print("the argument buffer is a %s and not one of ours, so "
		         "nothing can be encoded into it\n",
		         class_getName(object_getClass(buffer)));
		[_destination release];
		_destination = nil;
		return;
	}
	if (buffer != nil && [buffer mesaBuffer] == NULL) {
		rw_print("the argument buffer did not come from the compiler "
		         "library, so nothing can be encoded into it\n");
		[_destination release];
		_destination = nil;
		return;
	}
	if (buffer != nil && _layout.alignment != 0 && offset % _layout.alignment != 0) {
		rw_print("an argument buffer offset of %lu is not a multiple of "
		         "this encoder's alignment (%u), so the draw would look for the "
		         "encoding somewhere else\n", (unsigned long)offset, _layout.alignment);
		[_destination release];
		_destination = nil;
		return;
	}
	/* Retained, unlike the other back-pointers in this file, and for a measured
	 * reason: the records live in the compiler library WITH that buffer, so an
	 * application that released it while this encoder still pointed at it would have
	 * rwa_buffer_destroy free the records (and scrub them out of everyone else's) and
	 * leave this object holding a freed MTLBuffer to send -mesaBuffer to. Metal's own
	 * encoder outliving its argument buffer is an application's mistake; a crash in
	 * the driver is ours. */
	[buffer retain];
	[_destination release];
	_destination = buffer;
	_offset = offset;
}

/* Metal's array form: the same destination with an element's worth of offset added. The
 * arithmetic is Metal's own -- encodedLength per element -- and it is here rather than
 * declined because an application that encodes an ARRAY of sets is doing nothing this
 * driver cannot record. */
- (void)setArgumentBuffer:(id)buffer startOffset:(NSUInteger)offset
	     arrayElement:(NSUInteger)element
{
	[self setArgumentBuffer:buffer offset:offset + element * _layout.encoded_length];
}

/* The member an id names: a set's ids are not 0..n-1 once it has a struct in it (Metal
 * numbers a struct's members from the struct's own id), so it is looked up. NULL for an id
 * the set does not declare. */
- (const struct rwa_argbuf_member *)dtvMemberWithId:(NSUInteger)index
{
	for (unsigned i = 0; i < _layout.member_count; i++) {
		if (_layout.members[i].id == index) {
			return &_layout.members[i];
		}
	}
	return NULL;
}

/* Whether this encoder is in a state to record, said once per site: an id the set does
 * not declare is the mistake worth naming, because Metal would write a handle into the
 * buffer and the shader would read a descriptor that is not there. A descriptor set at a
 * VALUE's id is the other one: the shader reads those bytes as a number. */
- (BOOL)dtvReady:(NSUInteger)index for:(const char *)what
{
	if (_destination == nil) {
		if (!_complained) {
			rw_print("%s was encoded at id %lu with no argument buffer "
			         "set (Metal's -setArgumentBuffer:offset: has to name one "
			         "first)\n", what, (unsigned long)index);
			_complained = YES;
		}
		return NO;
	}
	const struct rwa_argbuf_member *m = [self dtvMemberWithId:index];

	if (m == NULL) {
		/* Which of the two layouts this is matters to whoever reads the line: a
		 * shader's set is the shader's business and an application cannot change
		 * it, while a set described with MTLArgumentDescriptors is the
		 * application's own and the id it just used is one it did not describe. */
		rw_print("%s was encoded at id %lu of %s that declares no such id (%u "
		         "member%s)\n", what, (unsigned long)index,
		         _fromModule ? "a set a shader declares" : "an encoder this "
		                       "application described",
		         _layout.member_count, _layout.member_count == 1 ? "" : "s");
		return NO;
	}
	BOOL value = strcmp(what, "constant data") == 0;

	if ((m->kind == RWA_ARGBUF_VALUE) != value) {
		rw_print("%s was encoded at id %lu, which the set declares as %s\n", what,
		         (unsigned long)index,
		         m->kind == RWA_ARGBUF_VALUE ? "a value (-constantDataAtIndex:)"
		                                     : "a descriptor");
		return NO;
	}
	if (_offset + _layout.encoded_length > [_destination length]) {
		rw_print("%s was encoded at offset %lu of an argument buffer of %lu "
		         "bytes, and the encoding is %u\n", what, (unsigned long)_offset,
		         (unsigned long)[_destination length], _layout.encoded_length);
		return NO;
	}
	return YES;
}

/*
 * The three that record. The KIND is the call, as it is in Metal; a member encoded with
 * the wrong one is refused at the draw, by name, where the shader's own declaration is in
 * hand -- not here, because one buffer may be encoded for a set this driver has never
 * seen a shader for.
 *
 * The library's sentence is passed through rather than replaced: it names the id and what
 * went wrong with it.
 */
- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	char why[512] = { 0 };

	if (![self dtvReady:index for:"a buffer"]) {
		return;
	}
	if (buffer != nil && ![buffer isKindOfClass:[DtvMetalBuffer class]]) {
		rw_print("the buffer encoded at id %lu is a %s and not one of "
		         "ours\n", (unsigned long)index,
		         class_getName(object_getClass(buffer)));
		return;
	}
	if (MESA(argbuf_encode_buffer, [_destination mesaBuffer], _offset, (unsigned)index,
				      [buffer mesaBuffer], offset, why, sizeof(why)) != 0) {
		rw_print("%s\n", why);
	}
}

- (void)setBuffers:(const id *)buffers
	   offsets:(const NSUInteger *)offsets
	 withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setBuffer:buffers[i] offset:offsets ? offsets[i] : 0
			atIndex:range.location + i];
	}
}

- (void)setTexture:(id)texture atIndex:(NSUInteger)index
{
	char why[512] = { 0 };

	if (![self dtvReady:index for:"a texture"]) {
		return;
	}
	if (texture != nil && ![texture isKindOfClass:[DtvMetalTexture class]]) {
		rw_print("the texture encoded at id %lu is a %s and not one of "
		         "ours\n", (unsigned long)index,
		         class_getName(object_getClass(texture)));
		return;
	}
	[(DtvMetalTexture *)texture dtvWaitForWriteBack:NO];   /* (its surface may be taken in here) */
	if (texture != nil) {
		[(DtvMetalTexture *)texture dtvEnterToRead];
	}
	if (MESA(argbuf_encode_texture, [_destination mesaBuffer], _offset, (unsigned)index,
				       [texture mesaTexture], why, sizeof(why)) != 0) {
		rw_print("%s\n", why);
	}
	if (texture != nil) {
		rw_pipe_leave();
	}
}

- (void)setTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setTexture:textures[i] atIndex:range.location + i];
	}
}

- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	char why[512] = { 0 };

	if (![self dtvReady:index for:"a sampler"]) {
		return;
	}
	if (sampler != nil && ![sampler isKindOfClass:[DtvMetalSampler class]]) {
		rw_print("the sampler encoded at id %lu is a %s and not one of "
		         "ours\n", (unsigned long)index,
		         class_getName(object_getClass(sampler)));
		return;
	}
	if (MESA(argbuf_encode_sampler, [_destination mesaBuffer], _offset, (unsigned)index,
				       [sampler mesaSampler], why, sizeof(why)) != 0) {
		rw_print("%s\n", why);
	}
}

- (void)setSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setSamplerState:samplers[i] atIndex:range.location + i];
	}
}

/*
 * -constantDataAtIndex: is where an application writes a VALUE member -- an `int` or a
 * `float4` inside the set rather than a descriptor -- and it is answered with the real
 * bytes of the argument buffer at that member's place, which is what Metal answers. The
 * place is the set's own layout (the struct's, from the module), and the shader reads the
 * value there: a set with values in it is bound as a buffer too, at its own index.
 */
- (void *)constantDataAtIndex:(NSUInteger)index
{
	if (![self dtvReady:index for:"constant data"]) {
		return NULL;
	}
	void *bytes = [_destination contents];

	if (bytes == NULL) {
		return NULL;
	}
	return (char *)bytes + _offset + [self dtvMemberWithId:index]->offset;
}

/*
 * A SET INSIDE A SET, declined by name. The frontend refuses a nested `air.indirect_buffer`
 * when it translates the shader -- one module of Resident Evil 4's 7 620 has one, the
 * kernel that encodes draws on the GPU -- so an encoder for one would be an object whose
 * records no pipeline could ever ask for.
 */
- (id)newArgumentEncoderForBufferAtIndex:(NSUInteger)index
{
	rw_print("-newArgumentEncoderForBufferAtIndex:%lu asks for an encoder for "
	         "a set INSIDE a set, and this port's frontend refuses a nested argument buffer "
	         "when it translates the shader, so there is nothing to encode for\n",
	         (unsigned long)index);
	return nil;
}

/*
 * The members that are not a buffer, a texture or a sampler. Every one of them is declined
 * BY NAME and for the same reason: the frontend refuses such a member when it translates
 * the shader ("a member that is not a buffer, a texture or a sampler"), so a record here
 * would be a record no draw could use -- and a silent no-op would leave the application
 * believing its set was encoded.
 */
- (void)dtvNoSuchMember:(const char *)what atIndex:(NSUInteger)index
{
	rw_print("%s was encoded at id %lu of an argument buffer, and this port "
	         "binds a buffer, a texture or a sampler member and refuses the rest when the "
	         "shader is translated; this encoding is dropped\n", what, (unsigned long)index);
}

- (void)setRenderPipelineState:(id)state atIndex:(NSUInteger)index
{
	(void)state;
	[self dtvNoSuchMember:"a render pipeline state" atIndex:index];
}
- (void)setRenderPipelineStates:(const id *)states withRange:(NSRange)range
{
	(void)states;
	[self dtvNoSuchMember:"render pipeline states" atIndex:range.location];
}
- (void)setComputePipelineState:(id)state atIndex:(NSUInteger)index
{
	(void)state;
	[self dtvNoSuchMember:"a compute pipeline state" atIndex:index];
}
- (void)setComputePipelineStates:(const id *)states withRange:(NSRange)range
{
	(void)states;
	[self dtvNoSuchMember:"compute pipeline states" atIndex:range.location];
}
- (void)setIndirectCommandBuffer:(id)buffer atIndex:(NSUInteger)index
{
	(void)buffer;
	[self dtvNoSuchMember:"an indirect command buffer" atIndex:index];
}
- (void)setIndirectCommandBuffers:(const id *)buffers withRange:(NSRange)range
{
	(void)buffers;
	[self dtvNoSuchMember:"indirect command buffers" atIndex:range.location];
}
- (void)setAccelerationStructure:(id)structure atIndex:(NSUInteger)index
{
	(void)structure;
	[self dtvNoSuchMember:"an acceleration structure" atIndex:index];
}
- (void)setVisibleFunctionTable:(id)table atIndex:(NSUInteger)index
{
	(void)table;
	[self dtvNoSuchMember:"a visible function table" atIndex:index];
}
- (void)setVisibleFunctionTables:(const id *)tables withRange:(NSRange)range
{
	(void)tables;
	[self dtvNoSuchMember:"visible function tables" atIndex:range.location];
}
- (void)setIntersectionFunctionTable:(id)table atIndex:(NSUInteger)index
{
	(void)table;
	[self dtvNoSuchMember:"an intersection function table" atIndex:index];
}
- (void)setIntersectionFunctionTables:(const id *)tables withRange:(NSRange)range
{
	(void)tables;
	[self dtvNoSuchMember:"intersection function tables" atIndex:range.location];
}

@end

/*
 * ---------------------------------------------------------------------------------------
 * -[MTLFunction newArgumentEncoderWithBufferIndex:], which is a method of METAL'S OWN
 * class and is therefore installed at RUNTIME here rather than written as a category.
 *
 * Two decisions, and the first one is measured. Metal's own implementation cannot work on
 * this port:
 *
 *   -[_MTLFunction newArgumentEncoderWithBufferIndex:] (0x181aef7f4) forwards to
 *   ...reflection:binaryArchives: (0x181aef85c), which asks
 *   -[_MTLFunction reflectionWithOptions:binaryArchives:] (0x181aef458) for the
 *   function's reflection -- and that one calls -compiler, which on this port is
 *   -[_MTLDevice compiler] (0x181aac128), a two-instruction stub answering nil
 *   (docs/metal.md 10.7: everything behind Metal's own compiler is nil here). The
 *   builder then walks `[reflection arguments]`, finds a count of zero, and takes its
 *   failure path (0x181aef924):
 *
 *     MTLReportFailure(0, "-[_MTLFunction newArgumentEncoderWithBufferIndex:reflection:"
 *                      "functionReflection:]", 0x22fc,
 *                      @"bufferIndex %lu does not identify an argument buffer")
 *
 *   and returns nil.
 *
 * So the choice is not between Apple's implementation and ours; it is between nil and an
 * encoder. And what Metal was missing is what this port HAS: -[_MTLFunction bitcodeData]
 * works (docs/metal.md 10.12, checked over all eleven functions of AV1SW.metallib), and
 * the frontend reads the set's layout straight out of those bytes. Resident Evil 4 sends
 * this selector; so does any application that writes `[[id(n)]]` structs in MSL instead
 * of building MTLArgumentDescriptors.
 *
 * The second decision is HOW, and a category is the obvious way and the wrong one: a
 * category on `_MTLFunction` makes this dylib import `_OBJC_CLASS_$__MTLFunction`, and a
 * private class symbol that does not bind is a dylib that does not LOAD -- which would
 * take the whole driver down for every Metal client in the process, not just this
 * selector. The one private class symbol this driver does import,
 * `_OBJC_CLASS_$__MTLDevice`, is imported by IOGPU.framework too and has been measured
 * loading on the phone; `ipsw dyld symaddr -b` finds nothing in the cache that imports
 * _MTLFunction's, so nothing says it would bind. class_replaceMethod needs no symbol at
 * all, and it is the same move ensure_spi already makes for MTLDeviceSPI.
 *
 * What it costs, said plainly: the method is replaced for every MTLFunction in the
 * process, Apple's daemons included. Nothing is lost by that -- the implementation it
 * replaces returns nil for all of them, for the reason above -- and nothing else of
 * _MTLFunction is touched.
 */
static id
rw_function_argument_encoder(id self, SEL cmd, NSUInteger index)
{
	id device = ((id (*)(id, SEL))objc_msgSend)(self, sel_getUid("device"));

	(void)cmd;
	if (![device isKindOfClass:[DtvMetalDevice class]]) {
		rw_print("-newArgumentEncoderWithBufferIndex: on a function whose device is "
		         "a %s and not ours\n", class_getName(object_getClass(device)));
		return nil;
	}
	return [(DtvMetalDevice *)device dtvArgumentEncoderForFunction:self
								  bufferIndex:index];
}

/* The same with Metal's out-parameter, which is answered nil: a reflection object needs
 * Metal's own compiler, and every pipeline path of this driver already says so. */
static id
rw_function_argument_encoder_reflection(id self, SEL cmd, NSUInteger index, id *reflection)
{
	if (reflection != NULL) {
		*reflection = nil;
	}
	return rw_function_argument_encoder(self, cmd, index);
}

/* Installed once per process, from ensure_spi -- which runs at +load (Metal loaded us, so
 * Metal is there) and again before the first device is made (a library can also be
 * brought in by hand, before Metal). A process without Metal's class simply has no
 * MTLFunction to answer for. */
static void ensure_specialization(void);

static void
ensure_function_encoder(void)
{
	static BOOL installed;
	Class fn = objc_lookUpClass("_MTLFunction");

	if (installed || fn == NULL) {
		return;
	}
	installed = YES;
	class_replaceMethod(fn, sel_getUid("newArgumentEncoderWithBufferIndex:"),
			    (IMP)rw_function_argument_encoder, "@@:Q");
	class_replaceMethod(fn, sel_getUid("newArgumentEncoderWithBufferIndex:reflection:"),
			    (IMP)rw_function_argument_encoder_reflection, "@@:Q^@");	ensure_specialization();
}

/*
 * FUNCTION CONSTANTS, which no pipeline of this driver has had until now.
 *
 * Metal specialises a function in -[_MTLFunctionInternal newSpecializedFunctionWithDescriptor:
 * destinationArchive:functionCache:...]: it hashes the constants and sends them to
 * -[device compiler] (specializedFunctionHash:requestData:airScript:constants:...), which
 * on this port is nil. So every -newFunctionWithName:constantValues: in the process came
 * to nothing, and the AIR this driver translated was always specialised with zeros
 * (tools/mesa/air/air_metal.c said so: "Function constants are taken as zero"). That is
 * CoreAnimation's uber shaders with every fc_has_* false and RenderBox's
 * `RB::Shader::Constant::_shader_state` -- the uint4 every one of its shaders branches on --
 * all zero.
 *
 * With boot-arg dtvmetal_fc=1 those methods are this driver's: the answer is a function of
 * the same class holding the same state as the unspecialised one, plus the constant values,
 * and when a pipeline is made from it (rw_function_air) the values go to libhakios-air with
 * a copy of the bitcode they belong to (rwa_constants_register).
 *
 * The function is a COPY because it has to be its own object: -newFunctionWithName: hands
 * out ONE cached function per name (-[_MTLLibrary newFunctionWithNameInternal:] looks it up
 * in a dictionary), and two specialisations of one function are two pipelines. The copy is
 * an instance of a subclass made at run time whose -dealloc does nothing: its ivars are the
 * original's, retained once more for it, and the original is kept alive by it, so nothing
 * it points at can be freed twice. What that costs is that a specialisation is never
 * freed -- one small object and one bitcode copy per variant, of which CoreAnimation makes
 * tens and keeps them all anyway.
 */
static char rw_key_base, rw_key_values, rw_key_air;

static bool
rw_function_constants_enabled(void)
{
	static int enabled = -1;

	if (enabled < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		enabled = dtv_boot_args(args, &size) == 0 &&
		    (at = strstr(args, "dtvmetal_fc=")) != NULL && (at == args || at[-1] == ' ') &&
		    at[strlen("dtvmetal_fc=")] == '1';
	}
	return enabled;
}

static void
rw_specialized_dealloc(id self, SEL cmd)
{
	(void)self; (void)cmd;   /* see above: a specialisation lives as long as the process */
}

static BOOL
rw_specialized_no(id self, SEL cmd)
{
	(void)self; (void)cmd;
	return NO;
}

static Class
rw_specialized_class(Class base)
{
	char name[256];

	snprintf(name, sizeof(name), "DtvSpecialized_%s", class_getName(base));
	Class sub = objc_getClass(name);
	if (sub != Nil) {
		return sub;
	}
	sub = objc_allocateClassPair(base, name, 0);
	if (sub == Nil) {
		return objc_getClass(name);   /* another thread made it first */
	}
	class_addMethod(sub, sel_getUid("dealloc"), (IMP)rw_specialized_dealloc, "v@:");
	/* specialised: Metal must not ask for constants again */
	class_addMethod(sub, sel_getUid("needsFunctionConstantValues"), (IMP)rw_specialized_no,
			"B@:");
	objc_registerClassPair(sub);
	return sub;
}

/* the specialisation of `base` with `values`, retained (a -new... method's answer) */
static id
rw_specialize(id base, id values)
{
	Class cls = object_getClass(base);
	Class sub = rw_specialized_class(cls);
	size_t size = class_getInstanceSize(cls);
	id copy = class_createInstance(sub, 0);

	if (copy == nil) {
		return nil;
	}
	/* every ivar, after the isa: the copy has its own isa and its own reference count */
	memcpy((char *)copy + sizeof(Class), (char *)base + sizeof(Class), size - sizeof(Class));
	for (Class c = cls; c != Nil && c != [NSObject class]; c = class_getSuperclass(c)) {
		unsigned count = 0;
		Ivar *ivars = class_copyIvarList(c, &count);

		for (unsigned i = 0; i < count; i++) {
			const char *type = ivar_getTypeEncoding(ivars[i]);

			if (type != NULL && type[0] == '@') {
				[*(id *)((char *)copy + ivar_getOffset(ivars[i])) retain];
			}
		}
		free(ivars);
	}
	{
		static unsigned made;

		made++;
		if (made <= 4 || made % 100 == 0) {
			rw_print("specialisation %u: %s\n", made,
			         [[((id (*)(id, SEL))objc_msgSend)(base, sel_getUid("name")) description] UTF8String]);
		}
	}
	objc_setAssociatedObject(copy, &rw_key_base, base, OBJC_ASSOCIATION_RETAIN);
	objc_setAssociatedObject(copy, &rw_key_values, [[values copy] autorelease],
				 OBJC_ASSOCIATION_RETAIN);
	return copy;
}

/*
 * CoreAnimation's GENERIC uber shader: fixed_frag_lph_* with fc_generic true, every feature on and the
 * configuration read from a buffer at run time. Nothing of it folds away -- 189,000 lines of NIR and 1,344 loops --
 * and on the phone backboardd asked for it nine times before its first frame and was killed by jetsam compiling
 * it (run glass1); compiled once and shared (libhakios-air's stage cache) it still froze the lock screen and
 * starved the system (glass6). Refused, CoreAnimation presented nothing at all (glass2). CoreAnimation draws with it
 * only until a configuration's specialised pipeline is ready, and those fold to a few seconds' work each.
 *
 * Boot-arg metal_generic: 0 refuses it; 1 compiles it; 2, the default, makes its pipelines with a stand-in
 * fragment shader that draws nothing (src/rw_null.metal, rw_null_air.h), so a layer is missing for its first
 * frames and then drawn by its specialised pipeline.
 */
static int
rw_generic_mode(void)
{
	static int mode = -1;

	if (mode < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		mode = 2;
		if (dtv_boot_args(args, &size) == 0 &&
		    (at = strstr(args, "dtvmetal_generic=")) != NULL && (at == args || at[-1] == ' ')) {
			mode = at[strlen("dtvmetal_generic=")] - '0';
			if (mode < 0 || mode > 2) {
				mode = 2;
			}
		}
	}
	return mode;
}

/* the first byte of the constant `name` as `values` gives it to `base`: false when it has none */
static bool
rw_constant_byte(id base, id values, NSString *name, uint8_t *byte)
{
	SEL value_of = sel_getUid("constantValueWithFunctionConstant:");

	if (base == nil || values == nil || ![values respondsToSelector:value_of]) {
		return false;
	}
	NSDictionary *declared = ((id (*)(id, SEL))objc_msgSend)(base, sel_getUid("functionConstantsDictionary"));
	id fc = [declared objectForKey:name];
	const uint8_t *p = fc != nil ? ((const void *(*)(id, SEL, id))objc_msgSend)(values, value_of, fc) : NULL;

	if (p != NULL) {
		*byte = *p;
	}
	return p != NULL;
}

/* whether `values`, given to `base`, are the generic uber shader's (fc_generic true) */
static bool
rw_is_generic(id base, id values)
{
	uint8_t generic = 0;

	return rw_constant_byte(base, values, @"fc_generic", &generic) && generic != 0;
}

/*
 * Whether a fragment shader of CoreAnimation's is to read the framebuffer though it was told it cannot.
 *
 * fixed_frag_* needs what it draws over in three cases: its blend is done in the shader (fc_blend_function
 * other than 0x3f, as 0x1a under the menu bar), its image IS what it draws over (fc_image_function 0x2a), or
 * it is the generic function, which takes both from its configuration buffer and blends source-over
 * itself. All of them read [[color(0)]], under fc_framebuffer_fetch, and CoreAnimation gives false here:
 * this device is of no Apple family, and no Mac that runs this macOS has any other. Without it they return
 * NaN or black, on Apple's own GPU as well, from the same constants. Here the text, title bars and corners
 * that the generic pipeline drew were black boxes (logs/screen_desk13b1_06.jpg), and the band under the
 * menu bar was black in every boot.
 *
 * So it is true for every function that declares it. fc_memoryless_index0 and 1 go with it: under the
 * fetch they name the attachment an image is read from in place of its texture, and -1 is none.
 * CoreAnimation gives 0 when there is no fetch, and -1 in the generic function's buffer; left at 0, what is
 * drawn over would be taken for the image.
 *
 * Compared on the Mac over the 35 configurations of a boot of the Pi 5: on Apple's GPU the 29 that read
 * nothing come out the same with and without, and the other six are defined at last; and ours, the
 * specialised functions and the generic one given each configuration, are within 0.002 of Apple's, all
 * 35. Both screens behind libdtv-air read a framebuffer: v3d from its tile buffer, softpipe from a copy.
 * dtvmetal_fetch=0 leaves the constants as they were given.
 */
static bool
rw_reads_framebuffer(id base, id values)
{
	static int off = -1;
	uint8_t given = 0;

	if (off < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		off = dtv_boot_args(args, &size) == 0 &&
		      strstr(args, "dtvmetal_fetch=0") != NULL;
	}
	if (off || !rw_constant_byte(base, values, @"fc_framebuffer_fetch", &given) || given != 0) {
		return false;
	}
	RW_ONCE("CoreAnimation's shaders are told they can read the framebuffer (fc_framebuffer_fetch; "
	        "boot-arg dtvmetal_fetch)\n");
	return true;
}

static id
rw_specialized_from_descriptor(id self, id descriptor, NSError **error)
{
	id values = descriptor != nil ?
	    ((id (*)(id, SEL))objc_msgSend)(descriptor, sel_getUid("constantValues")) : nil;

	if (error != NULL) {
		*error = nil;
	}
	if (values == nil) {
		return [self retain];
	}
	if (rw_generic_mode() == 0 && rw_is_generic(self, values)) {
		static unsigned refused;
		if (++refused <= 4 || refused % 50 == 0) {
			rw_print("specialisation refused (%u so far): %s with fc_generic, CoreAnimation's generic uber "
			         "shader, which this driver cannot compile in reasonable time or memory\n", refused,
			         [[((id (*)(id, SEL))objc_msgSend)(self, sel_getUid("name")) description] UTF8String]);
		}
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"DtvMetal" code:2 userInfo:@{
			    NSLocalizedDescriptionKey: @"the generic uber shader is not compiled on this device" }];
		}
		return nil;
	}
	id copy = rw_specialize(self, values);
	if (copy == nil && error != NULL) {
		*error = [NSError errorWithDomain:@"DtvMetal" code:1 userInfo:@{
		    NSLocalizedDescriptionKey: @"the function could not be specialised" }];
	}
	return copy;
}

typedef id (*rw_spec4_t)(id, SEL, id, id, id, NSError **);
typedef id (*rw_spec5_t)(id, SEL, id, id, id, id, NSError **);
typedef void (*rw_spec_async_t)(id, SEL, id, id, id, BOOL, id);
typedef void (*rw_spec_async_task_t)(id, SEL, id, id, id, BOOL, id, id);
static rw_spec4_t rw_metal_spec4;
static rw_spec5_t rw_metal_spec5;
static rw_spec_async_t rw_metal_spec_async;
static rw_spec_async_task_t rw_metal_spec_async_task;

/* -newSpecializedFunctionWithDescriptor:destinationArchive:functionCache:error: */
static id
rw_spec4(id self, SEL cmd, id descriptor, id archive, id cache, NSError **error)
{
	if (!rw_function_constants_enabled()) {
		return rw_metal_spec4(self, cmd, descriptor, archive, cache, error);
	}
	return rw_specialized_from_descriptor(self, descriptor, error);
}

/* ...functionCache:compilerTask:error: */
static id
rw_spec5(id self, SEL cmd, id descriptor, id archive, id cache, id task, NSError **error)
{
	if (!rw_function_constants_enabled()) {
		return rw_metal_spec5(self, cmd, descriptor, archive, cache, task, error);
	}
	return rw_specialized_from_descriptor(self, descriptor, error);
}

/* the asynchronous two, whose handler takes (id<MTLFunction>, NSError *) */
static void
rw_spec_async(id self, SEL cmd, id descriptor, id archive, id cache, BOOL sync, id handler)
{
	if (!rw_function_constants_enabled()) {
		rw_metal_spec_async(self, cmd, descriptor, archive, cache, sync, handler);
		return;
	}
	NSError *error = nil;
	id fn = rw_specialized_from_descriptor(self, descriptor, &error);
	if (handler != nil) {
		((void (^)(id, NSError *))handler)(fn, error);
	}
	[fn release];
}

static void
rw_spec_async_task(id self, SEL cmd, id descriptor, id archive, id cache, BOOL sync, id task,
		   id handler)
{
	if (!rw_function_constants_enabled()) {
		rw_metal_spec_async_task(self, cmd, descriptor, archive, cache, sync, task, handler);
		return;
	}
	rw_spec_async(self, cmd, descriptor, archive, cache, sync, handler);
}

static void
ensure_specialization(void)
{
	Class fn = objc_lookUpClass("_MTLFunctionInternal");
	struct { const char *sel; IMP imp; void **orig; const char *types; } hooks[] = {
		{ "newSpecializedFunctionWithDescriptor:destinationArchive:functionCache:error:",
		  (IMP)rw_spec4, (void **)&rw_metal_spec4, "@@:@@@^@" },
		{ "newSpecializedFunctionWithDescriptor:destinationArchive:functionCache:compilerTask:error:",
		  (IMP)rw_spec5, (void **)&rw_metal_spec5, "@@:@@@@^@" },
		{ "newSpecializedFunctionWithDescriptor:destinationArchive:functionCache:sync:completionHandler:",
		  (IMP)rw_spec_async, (void **)&rw_metal_spec_async, "v@:@@@B@?" },
		{ "newSpecializedFunctionWithDescriptor:destinationArchive:functionCache:sync:compilerTask:completionHandler:",
		  (IMP)rw_spec_async_task, (void **)&rw_metal_spec_async_task, "v@:@@@B@@?" },
	};

	if (fn == Nil) {
		rw_print("no _MTLFunctionInternal in this process: function constants stay zero\n");
		return;
	}
	for (size_t i = 0; i < sizeof(hooks) / sizeof(hooks[0]); i++) {
		SEL sel = sel_getUid(hooks[i].sel);
		Method m = class_getInstanceMethod(fn, sel);

		if (m == NULL) {
			rw_print("-[_MTLFunctionInternal %s] is not there: that road to a "
			         "specialised function is left as Metal has it\n", hooks[i].sel);
			continue;
		}
		*hooks[i].orig = (void *)method_getImplementation(m);
		class_replaceMethod(fn, sel, hooks[i].imp, hooks[i].types);
	}
}

/* How many bytes Metal keeps for a constant of MTLDataType `type`: the scalar's size times
 * the component count, a 3-vector packed (component i at i * scalar). 0: not a type a
 * function constant can have. */
static unsigned
rw_data_type_size(NSUInteger type)
{
	struct { unsigned first, last, scalar; } runs[] = {
		{ 3, 6, 4 },      /* Float .. Float4 */
		{ 16, 19, 2 },    /* Half .. Half4 */
		{ 29, 32, 4 },    /* Int .. Int4 */
		{ 33, 36, 4 },    /* UInt .. UInt4 */
		{ 37, 40, 2 },    /* Short .. Short4 */
		{ 41, 44, 2 },    /* UShort .. UShort4 */
		{ 45, 48, 1 },    /* Char .. Char4 */
		{ 49, 52, 1 },    /* UChar .. UChar4 */
		{ 53, 56, 1 },    /* Bool .. Bool4 */
		{ 81, 84, 8 },    /* Long .. Long4 */
		{ 85, 88, 8 },    /* ULong .. ULong4 */
	};

	for (size_t i = 0; i < sizeof(runs) / sizeof(runs[0]); i++) {
		if (type >= runs[i].first && type <= runs[i].last) {
			return runs[i].scalar * (unsigned)(type - runs[i].first + 1);
		}
	}
	return 0;
}

/*
 * The AIR a pipeline is made from. For a function this driver specialised it is a copy of
 * the bytes -- one per specialisation, so that libhakios-air can tell two specialisations of
 * one function apart by address -- registered with the values of every constant the
 * function declares. Metal's own -functionConstantsDictionary (read from the library's
 * metadata, no compiler involved) says which constants there are, and the values object
 * answers for each one, by index or by name, whichever way the application set it.
 */
static NSData *
rw_function_air(id function)
{
	static SEL bitcode;

	if (bitcode == NULL) {
		bitcode = sel_getUid("bitcodeData");
	}
	NSData *air = ((NSData *(*)(id, SEL))objc_msgSend)(function, bitcode);
	id values = objc_getAssociatedObject(function, &rw_key_values);

	if (values == nil || air == nil || [air length] == 0) {
		return air;
	}
	NSData *own = objc_getAssociatedObject(function, &rw_key_air);
	if (own != nil) {
		return own;
	}
	if (mesa.constants_register == NULL) {
		RW_ONCE("libdtv-air.dylib has no rwa_constants_register: it is older than this "
		        "driver, and every function constant stays zero\n");
		return air;
	}
	id base = objc_getAssociatedObject(function, &rw_key_base);
	NSDictionary *declared = ((id (*)(id, SEL))objc_msgSend)(base != nil ? base : function,
							 sel_getUid("functionConstantsDictionary"));
	SEL value_of = sel_getUid("constantValueWithFunctionConstant:");

	if (declared == nil || ![values respondsToSelector:value_of]) {
		RW_ONCE("a specialised function whose constants cannot be read (%s): it is "
		        "translated with zeros, as before\n",
		        declared == nil ? "no functionConstantsDictionary" :
		        "the values do not answer constantValueWithFunctionConstant:");
		return air;
	}
	unsigned count = 0, cap = (unsigned)[declared count];
	struct rwa_constant *list = calloc(cap ? cap : 1, sizeof(*list));
	const bool reads_framebuffer = rw_reads_framebuffer(base, values);
	for (id name in declared) {
		id fc = [declared objectForKey:name];
		NSUInteger type = ((NSUInteger (*)(id, SEL))objc_msgSend)(fc, sel_getUid("type"));
		NSUInteger index = ((NSUInteger (*)(id, SEL))objc_msgSend)(fc, sel_getUid("index"));
		const void *p = ((const void *(*)(id, SEL, id))objc_msgSend)(values, value_of, fc);
		unsigned size = rw_data_type_size(type);

		if (p == NULL || count >= cap) {
			continue;   /* not given: undefined, which the module may ask about */
		}
		if (size == 0 || size > sizeof(list[count].bytes)) {
			RW_ONCE("function constant %s has MTLDataType %lu, which this driver has no "
			        "size for: it is left undefined\n", [[name description] UTF8String],
			        (unsigned long)type);
			continue;
		}
		list[count].index = (unsigned)index;
		list[count].size = size;
		memcpy(list[count].bytes, p, size);
		if (size == 1 && reads_framebuffer) {   /* (rw_reads_framebuffer) */
			NSString *constant = [name description];

			if ([constant isEqualToString:@"fc_framebuffer_fetch"]) {
				list[count].bytes[0] = 1;
			} else if ([constant hasPrefix:@"fc_memoryless_index"]) {
				list[count].bytes[0] = 0xff;
			}
		}
		count++;
	}
	own = [NSData dataWithBytes:[air bytes] length:[air length]];
	mesa.constants_register([own bytes], [own length], list, count);
	/* every value, as bytes: what a specialisation of RenderBox's uber shaders was given is the one
	 * thing the Mac cannot produce for itself (glass23: uber_fragment hung the GPU), and with it
	 * glassref replays the same specialisation against Apple's GPU */
	{
		static unsigned said;
		if (said++ < 400) {
			char line[1024];
			int at = snprintf(line, sizeof(line), "fcvals %s:", [[((id (*)(id, SEL))objc_msgSend)(function,
			                  sel_getUid("name")) description] UTF8String]);
			for (unsigned i = 0; i < count && at < (int)sizeof(line) - 48; i++) {
				at += snprintf(line + at, sizeof(line) - at, " %u=", list[i].index);
				for (unsigned k = 0; k < list[i].size && at < (int)sizeof(line) - 4; k++)
					at += snprintf(line + at, sizeof(line) - at, "%02x", list[i].bytes[k]);
			}
			rw_print("%s\n", line);
		}
	}
	{
		static unsigned specialised;
		static unsigned long long bytes;

		specialised++;
		bytes += [own length];
		if (specialised <= 8 || specialised % 32 == 0) {
			rw_print("function constants: %s, %u of the %u it declares given (%u specialised so "
			         "far, %llu KB of bitcode kept)\n",
			         [[((id (*)(id, SEL))objc_msgSend)(function, sel_getUid("name")) description]
			             UTF8String], count, cap, specialised, bytes >> 10);
		}
	}
	free(list);
	objc_setAssociatedObject(function, &rw_key_air, own, OBJC_ASSOCIATION_RETAIN);
	return own;
}

/*
 * -------------------------------------------------------------------------------------
 * CORE IMAGE'S [[stitchable]] FUNCTIONS (boot-arg dtvmetal_ci=name,name,...)
 *
 * Core Image compiles a CIKL kernel to Metal source with a [[stitchable]] function,
 * compiles that with -newLibraryWithSource:options:error: (which this device answers),
 * and then reads the function's reflection: -returnType, -functionType (5, visible),
 * -arguments, and per argument -type, -name, -dataTypeDescription.dataType, and for
 * struct arguments -typeName and -members[i].dataType. It compares all of that with its
 * own parse of the CIKL parameters in CIKernelReflection::consolidate, and writes
 * through what it finds.
 *
 * On Apple's device those answers come from -[_MTLFunctionInternal
 * initializeStitchableFunctionMetadata], which sends [[device compiler]
 * reflectionWithFunction:self options:0x20000000 sync:YES completionHandler:]. This
 * device's -compiler is nil (see the comment at newComputePipelineStateWithDescriptor:),
 * so both -arguments and -returnType stay nil, Core Image takes nil for zero arguments,
 * and the first kernelWithString: writes through a null pointer.
 *
 * The answers are in the function's own bitcodeData: the AIR of a [[stitchable]]
 * function carries an air.visible metadata node whose air.stitching_info lists the
 * return type and each argument with its name and type descriptor. stitchable.m reads
 * them out of the bitcode with Apple's libLLVM.dylib; this block replaces -arguments
 * and -returnType on _MTLFunctionInternal so that a function whose device is ours and
 * whose functionType is 5 answers with what stitchable.m built, cached per function,
 * and calls the original implementation for every other function. The reference for
 * the values is tests/stitchable_ref.m, run on a Mac whose own device answers all of
 * this; tests/test_stitchable.py compares the two field by field.
 *
 * Only in the programs named by dtvmetal_ci= (read like the other dtvmetal_*=
 * program lists, rw_named_here), or in all of them with dtvmetal_auto='s bit 4:
 * unset, nothing changes for anybody.
 * -------------------------------------------------------------------------------------
 */

static char rw_key_stitch_args, rw_key_stitch_ret;

static BOOL
rw_stitchable_enabled(void)
{
	static int enabled = -1;

	if (enabled < 0) {
		enabled = rw_named_here("dtvmetal_ci=") == 1 || (rw_rules() & RW_AUTO_CORE_IMAGE) != 0;
	}
	return enabled != 0;
}

/* The originals of the two replaced methods, kept so that every function that is not
 * ours (or not stitchable) is answered exactly as Metal would answer it. */
static IMP rw_metal_arguments, rw_metal_return_type;

/* Whether the function is one this block answers: our device, functionType 5. */
static BOOL
rw_is_our_stitchable(id function)
{
	static SEL device_sel, type_sel;
	id device;
	NSUInteger ftype;

	if (device_sel == NULL) {
		device_sel = sel_getUid("device");
		type_sel = sel_getUid("functionType");
	}
	device = ((id (*)(id, SEL))objc_msgSend)(function, device_sel);
	if (![device isKindOfClass:[DtvMetalDevice class]]) {
		return NO;
	}
	ftype = ((NSUInteger (*)(id, SEL))objc_msgSend)(function, type_sel);
	return ftype == 5;
}

static NSArray *
rw_stitch_arguments(id self, SEL cmd)
{
	NSArray *cached;
	NSData *air;
	NSString *name;

	if (!rw_stitchable_enabled() || !rw_is_our_stitchable(self)) {
		return ((NSArray * (*)(id, SEL))rw_metal_arguments)(self, cmd);
	}
	cached = objc_getAssociatedObject(self, &rw_key_stitch_args);
	if (cached != nil) {
		return cached;
	}
	air = ((NSData * (*)(id, SEL))objc_msgSend)(self, sel_getUid("bitcodeData"));
	name = ((NSString * (*)(id, SEL))objc_msgSend)(self, sel_getUid("name"));
	cached = dtv_stitchable_arguments(air, name);
	if (cached == nil) {
		/* No air.visible entry: answer the original, which is nil here. */
		return ((NSArray * (*)(id, SEL))rw_metal_arguments)(self, cmd);
	}
	objc_setAssociatedObject(self, &rw_key_stitch_args, cached,
				 OBJC_ASSOCIATION_RETAIN);
	{
		static unsigned said;
		id ret = objc_getAssociatedObject(self, &rw_key_stitch_ret);
		NSUInteger dt;

		if (ret == nil) {
			/* returnType may not have been asked yet; build it for the
			 * log line. */
			ret = dtv_stitchable_return_type(air, name);
		}
		dt = ret != nil ?
		    ((NSUInteger (*)(id, SEL))objc_msgSend)(ret, sel_getUid("dataType")) : 0;
		if (said++ == 0) {
			rw_print("stitchable: first function answered: %s, %lu arguments, "
				 "return dataType %lu\n", [name UTF8String],
				 (unsigned long)[cached count], (unsigned long)dt);
		}
	}
	return cached;
}

static id
rw_stitch_return_type(id self, SEL cmd)
{
	id cached;
	NSData *air;
	NSString *name;

	if (!rw_stitchable_enabled() || !rw_is_our_stitchable(self)) {
		return ((id (*)(id, SEL))rw_metal_return_type)(self, cmd);
	}
	cached = objc_getAssociatedObject(self, &rw_key_stitch_ret);
	if (cached != nil) {
		return cached;
	}
	air = ((NSData * (*)(id, SEL))objc_msgSend)(self, sel_getUid("bitcodeData"));
	name = ((NSString * (*)(id, SEL))objc_msgSend)(self, sel_getUid("name"));
	cached = dtv_stitchable_return_type(air, name);
	if (cached == nil) {
		return ((id (*)(id, SEL))rw_metal_return_type)(self, cmd);
	}
	objc_setAssociatedObject(self, &rw_key_stitch_ret, cached,
				 OBJC_ASSOCIATION_RETAIN);
	return cached;
}

/* Installed once per process, from ensure_spi like ensure_function_encoder. The
 * replacement is on _MTLFunctionInternal, the class whose -arguments and -returnType
 * stay nil without a compiler; _MTLFunction itself is left alone. */
static void
ensure_stitchable(void)
{
	static BOOL installed;
	Class fn = objc_lookUpClass("_MTLFunctionInternal");
	Method m;

	if (installed || fn == Nil || !rw_stitchable_enabled()) {
		return;   /* installed only where dtvmetal_ci= or dtvmetal_auto= says */
	}
	installed = YES;
	m = class_getInstanceMethod(fn, sel_getUid("arguments"));
	if (m != NULL) {
		rw_metal_arguments = method_getImplementation(m);
		class_replaceMethod(fn, sel_getUid("arguments"),
				    (IMP)rw_stitch_arguments, "@@:");
	}
	m = class_getInstanceMethod(fn, sel_getUid("returnType"));
	if (m != NULL) {
		rw_metal_return_type = method_getImplementation(m);
		class_replaceMethod(fn, sel_getUid("returnType"),
				    (IMP)rw_stitch_return_type, "@@:");
	}
}
