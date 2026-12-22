/*
 * glcoreir.m — convert Apple's GLCoreIR function blobs to AIR with Apple's own converter.
 *
 * See glcoreir.h for the contract and build/scratch/gl-re/NOTES.md for the study behind
 * it. In one paragraph: macOS's OpenGL over Metal makes its functions with
 * -newFunctionWithGLCoreIR:inputsDescription:functionType: and their -bitcodeData is a
 * serialized GLCoreIR blob, not LLVM bitcode, so a Metal driver that reads bitcodeData
 * refuses the pipeline. Apple ships the converter in-process — libGLDPlugin32023.dylib
 * (inside AppleMetalOpenGLRenderer.bundle) turns the blob into an LLVM module over a
 * context of GPUCompiler's libLLVM.dylib — and this file makes that call lazily, under a
 * lock, with a fresh context per call and everything disposed before returning.
 *
 * Two things the study measured that this file depends on:
 *
 * - The plugin data pointer is never NULL (the converter crashes on NULL). The vertex
 *   stage takes 16 zero bytes; the fragment stage must take the render pipeline
 *   descriptor's own serialized fragment data (-newSerializedFragmentDataWithFlags:options:
 *   with flags 0x21c), which dtv_glcoreir_fragment_plugin_data reads off the descriptor.
 *
 * - The converter reads its plugin data as a fixed-size structure and does not stop at
 *   the length it is handed: on the macOS 27.0.1 host, buffers shorter than about a
 *   hundred bytes were read past, and what followed them in memory decided whether the
 *   conversion succeeded, failed, or crashed (a static 16-byte zero array crashed the
 *   vertex conversion outright). dtv_glcoreir_to_air therefore copies the plugin data
 *   into a zero-padded buffer, so the bytes past the data are defined and the same blob
 *   converted twice answers the same module. This is also why the host test converts
 *   one blob per process: repeated conversions of one blob with different plugin data
 *   were measured to fail or crash inside the plugin.
 *
 * SPDX-License-Identifier: MIT
 */

#import "glcoreir.h"

#import <dispatch/dispatch.h>
#import <dlfcn.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define DTV_GL_LLVM_PATH \
	"/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib"
#define DTV_GL_PLUGIN_PATH \
	"/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/PlugIns/libGLDPlugin32023.dylib"

/* The LLVM C API of GPUCompiler's libLLVM, and the one entry point of the GLD plugin. */
typedef void *(*dtv_gl_context_create_fn)(void);
typedef void (*dtv_gl_context_dispose_fn)(void *);
typedef void *(*dtv_gl_write_bitcode_fn)(void *);
typedef const void *(*dtv_gl_buffer_start_fn)(void *);
typedef size_t (*dtv_gl_buffer_size_fn)(void *);
typedef void (*dtv_gl_dispose_buffer_fn)(void *);
typedef void (*dtv_gl_dispose_module_fn)(void *);
typedef void *(*dtv_gl_generate_fn)(void *ctx, const void *ir, size_t len, const void *pd,
				    size_t pdLen, void **ret, size_t *retLen);

static struct {
	BOOL attempted;
	BOOL ready;
	char error[256];
	dtv_gl_context_create_fn context_create;
	dtv_gl_context_dispose_fn context_dispose;
	dtv_gl_write_bitcode_fn write_bitcode;
	dtv_gl_buffer_start_fn buffer_start;
	dtv_gl_buffer_size_fn buffer_size;
	dtv_gl_dispose_buffer_fn dispose_buffer;
	dtv_gl_dispose_module_fn dispose_module;
	dtv_gl_generate_fn generate;
} dtv_gl;

/* One lock for the whole call, not just the dlopen: the converter is Apple's private
 * plugin, its thread safety is not written down, and a conversion is rare enough (one per
 * GL pipeline a program makes) that serializing them costs nothing. */
static pthread_mutex_t dtv_gl_lock = PTHREAD_MUTEX_INITIALIZER;

static void
dtv_gl_say(char *why, size_t whylen, const char *fmt, ...)
{
	va_list ap;

	if (why == NULL || whylen == 0)
		return;
	va_start(ap, fmt);
	vsnprintf(why, whylen, fmt, ap);
	va_end(ap);
}

/* Called with dtv_gl_lock held. Loads both dylibs and resolves every entry point once per
 * process; a failure is remembered and answered the same way every time. */
static BOOL
dtv_gl_init_locked(void)
{
	void *llvm, *plugin;
	void (*initialize)(void);

	if (dtv_gl.attempted)
		return dtv_gl.ready;
	dtv_gl.attempted = YES;
	llvm = dlopen(DTV_GL_LLVM_PATH, RTLD_NOW | RTLD_LOCAL);
	plugin = dlopen(DTV_GL_PLUGIN_PATH, RTLD_NOW | RTLD_LOCAL);
	if (llvm == NULL || plugin == NULL) {
		dtv_gl_say(dtv_gl.error, sizeof(dtv_gl.error),
			   "the GLCoreIR converter is not here: dlopen(%s) %s, dlopen(%s) %s",
			   DTV_GL_LLVM_PATH, llvm != NULL ? "ok" : dlerror(),
			   DTV_GL_PLUGIN_PATH, plugin != NULL ? "ok" : dlerror());
		return NO;
	}
	dtv_gl.context_create = dlsym(llvm, "LLVMContextCreate");
	dtv_gl.context_dispose = dlsym(llvm, "LLVMContextDispose");
	dtv_gl.write_bitcode = dlsym(llvm, "LLVMWriteBitcodeToMemoryBuffer");
	dtv_gl.buffer_start = dlsym(llvm, "LLVMGetBufferStart");
	dtv_gl.buffer_size = dlsym(llvm, "LLVMGetBufferSize");
	dtv_gl.dispose_buffer = dlsym(llvm, "LLVMDisposeMemoryBuffer");
	dtv_gl.dispose_module = dlsym(llvm, "LLVMDisposeModule");
	dtv_gl.generate =
	    dlsym(plugin, "oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData");
	initialize = dlsym(plugin, "oglCodeGenServiceInitialize");
	if (dtv_gl.context_create == NULL || dtv_gl.context_dispose == NULL ||
	    dtv_gl.write_bitcode == NULL || dtv_gl.buffer_start == NULL ||
	    dtv_gl.buffer_size == NULL || dtv_gl.dispose_buffer == NULL ||
	    dtv_gl.dispose_module == NULL || dtv_gl.generate == NULL || initialize == NULL) {
		dtv_gl_say(dtv_gl.error, sizeof(dtv_gl.error),
			   "the GLCoreIR converter's dylibs are here but an entry point is "
			   "missing (a different compiler generation than 32023?)");
		return NO;
	}
	initialize();
	dtv_gl.ready = YES;
	return YES;
}

/* Whether Apple's u32 length is still attached in front of the payload: the first u32 is
 * then the payload's own length and the second a tag this converter knows. Returns the
 * tag through `tag` when it is. */
static BOOL
dtv_gl_length_prefix(NSData *blob, uint32_t *tag)
{
	const uint8_t *b = [blob bytes];
	NSUInteger n = [blob length];
	uint32_t len, value;

	if (b == NULL || n < 8)
		return NO;
	memcpy(&len, b, 4);
	memcpy(&value, b + 4, 4);
	if (len != n - 4)
		return NO;
	switch (value) {
	case 0:
	case 1:
	case 2:
	case 3:
	case 4:
	case 0x0B17C0DE:
		*tag = value;
		return YES;
	default:
		return NO;
	}
}

uint32_t
dtv_glcoreir_tag(NSData *bitcodeData)
{
	uint32_t tag = 0;

	if (bitcodeData == nil)
		return 0;
	if (dtv_gl_length_prefix(bitcodeData, &tag))
		return tag;
	if ([bitcodeData length] < 4)
		return 0;
	memcpy(&tag, [bitcodeData bytes], 4);
	return tag;
}

NSData *
dtv_glcoreir_payload(NSData *bitcodeData, BOOL *stripped)
{
	uint32_t tag;

	if (stripped != NULL)
		*stripped = NO;
	if (bitcodeData == nil || [bitcodeData length] < 4)
		return nil;
	if (dtv_gl_length_prefix(bitcodeData, &tag)) {
		if (stripped != NULL)
			*stripped = YES;
		return [bitcodeData subdataWithRange:NSMakeRange(4, [bitcodeData length] - 4)];
	}
	return bitcodeData;
}

NSData *
dtv_glcoreir_fragment_plugin_data(id renderPipelineDescriptor)
{
	static SEL serialize;
	id serialized;
	dispatch_data_t data;
	NSMutableData *bytes;

	if (serialize == NULL)
		serialize = sel_getUid("newSerializedFragmentDataWithFlags:options:");
	if (renderPipelineDescriptor == nil ||
	    ![renderPipelineDescriptor respondsToSelector:serialize])
		return nil;
	/* flags 0x21c and options 0 are what AppleMetalOpenGLRenderer passes (study,
	 * gl-re/NOTES.md); the answer is a dispatch_data of about 18 bytes. */
	serialized = ((id (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)(
	    renderPipelineDescriptor, serialize, 0x21c, 0);
	if (serialized == nil)
		return nil;
	if ([serialized isKindOfClass:[NSData class]])
		return serialized;
	data = (dispatch_data_t)serialized;
	bytes = [NSMutableData dataWithCapacity:dispatch_data_get_size(data)];
	dispatch_data_apply(data, ^bool(dispatch_data_t region, size_t offset, const void *buffer,
				       size_t size) {
		(void)region;
		(void)offset;
		[bytes appendBytes:buffer length:size];
		return true;
	});
	return bytes;
}

NSData *
dtv_glcoreir_to_air(NSData *blob, BOOL fragment, NSData *pluginData, NSData **pluginReturn,
		    char *why, size_t whylen)
{
	/* The converter reads its plugin data as a fixed-size structure and does NOT stop
	 * at the length it is handed -- measured on the macOS 27.0.1 host: a buffer
	 * shorter than about a hundred bytes was read past, and what followed it in
	 * memory decided whether the conversion succeeded, failed, or crashed (a static
	 * 16-byte zero array crashed the vertex conversion outright). So the data is
	 * copied into a zero-padded buffer first: the bytes past the data are defined --
	 * zeros -- and the same blob converted twice answers the same module. The length
	 * passed is still the data's own, as Apple passes it. */
	enum { DTV_GL_PD_MIN_CAPACITY = 256 };
	const void *pd;
	size_t pdLen, capacity;
	void *padded;
	NSData *air = nil;

	if (why != NULL && whylen > 0)
		why[0] = '\0';
	if (pluginReturn != NULL)
		*pluginReturn = nil;
	if (blob == nil || [blob length] < 4) {
		dtv_gl_say(why, whylen, "a GLCoreIR blob shorter than its own tag");
		return nil;
	}
	if (pluginData == nil && fragment) {
		dtv_gl_say(why, whylen,
			   "the fragment stage must be converted with the render pipeline "
			   "descriptor's serialized fragment data "
			   "(dtv_glcoreir_fragment_plugin_data), and the descriptor gave none");
		return nil;
	}
	pdLen = pluginData != nil ? [pluginData length] : 16;   /* the study's vertex zeros */
	capacity = pdLen < DTV_GL_PD_MIN_CAPACITY ? DTV_GL_PD_MIN_CAPACITY : pdLen;
	padded = calloc(1, capacity);
	if (padded == NULL) {
		dtv_gl_say(why, whylen, "no memory for the converter's plugin data");
		return nil;
	}
	if (pluginData != nil)
		memcpy(padded, [pluginData bytes], pdLen);
	pd = padded;
	pthread_mutex_lock(&dtv_gl_lock);
	if (!dtv_gl_init_locked()) {
		dtv_gl_say(why, whylen, "%s", dtv_gl.error);
		goto out;
	}
	{
		void *ctx = dtv_gl.context_create();
		void *ret = NULL;
		size_t retLen = 0;
		void *module;
		void *buffer;

		if (ctx == NULL) {
			dtv_gl_say(why, whylen, "LLVMContextCreate returned NULL");
			goto out;
		}
		module = dtv_gl.generate(ctx, [blob bytes], [blob length], pd, pdLen, &ret,
					 &retLen);
		if (module == NULL) {
			dtv_gl_say(why, whylen,
				   "Apple's GLCoreIR converter returned no module for the "
				   "%lu-byte %s blob (tag %u)",
				   (unsigned long)[blob length], fragment ? "fragment" : "vertex",
				   dtv_glcoreir_tag(blob));
			dtv_gl.context_dispose(ctx);
			goto out;
		}
		buffer = dtv_gl.write_bitcode(module);
		if (buffer == NULL) {
			dtv_gl_say(why, whylen,
				   "the converted module could not be written out as bitcode");
			dtv_gl.dispose_module(module);
			dtv_gl.context_dispose(ctx);
			goto out;
		}
		air = [NSData dataWithBytes:dtv_gl.buffer_start(buffer)
				     length:dtv_gl.buffer_size(buffer)];
		if (pluginReturn != NULL && ret != NULL && retLen > 0)
			*pluginReturn = [NSData dataWithBytes:ret length:retLen];
		/* ret is the plugin's own allocation and how it is given back is not
		 * written down anywhere; it is copied out and left, as the study's host
		 * test did. One small plist per converted function. */
		dtv_gl.dispose_buffer(buffer);
		dtv_gl.dispose_module(module);
		dtv_gl.context_dispose(ctx);
	}
out:
	pthread_mutex_unlock(&dtv_gl_lock);
	free(padded);
	return air;
}

@implementation DtvGLAnswers
/* Anything else the renderer asks is answered nil (zero) rather than raising: the full
 * list of selectors it sends a reflection object or an argument is not written down, and an
 * unrecognized selector here would take the window server down. */
- (NSMethodSignature *)methodSignatureForSelector:(SEL)aSelector
{
	NSMethodSignature *signature = [super methodSignatureForSelector:aSelector];

	if (signature == nil)
		signature = [NSMethodSignature signatureWithObjCTypes:"@@:"];
	return signature;
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
	NSUInteger length = [[invocation methodSignature] methodReturnLength];

	if (length > 0) {
		void *zeros = calloc(1, length);
		[invocation setReturnValue:zeros];
		free(zeros);
	}
}

@end

@implementation DtvGLArgument {
	NSString *_name;
	NSUInteger _type, _index, _size;
	BOOL _active;
}

- (instancetype)initWithName:(const char *)name type:(NSUInteger)type index:(NSUInteger)index
			size:(NSUInteger)size active:(BOOL)active
{
	self = [super init];
	if (self != nil) {
		_name = [([NSString stringWithUTF8String:name] ?: @"") copy];
		_type = type;
		_index = index;
		_size = size;
		_active = active;
	}
	return self;
}

- (void)dealloc
{
	[_name release];
	[super dealloc];
}

- (NSString *)name
{
	return _name;
}

- (NSUInteger)type
{
	return _type;
}

- (NSUInteger)index
{
	return _index;
}

- (NSUInteger)bufferDataSize
{
	return _size;
}

- (BOOL)isActive
{
	return _active;
}

- (NSString *)description
{
	return [NSString stringWithFormat:@"%@:type%lu@%lu%s", _name, (unsigned long)_type,
					  (unsigned long)_index, _active ? "" : "(unused)"];
}
@end

@implementation DtvGLCoreIRReflection {
	NSData *_vertexReturn;
	NSData *_fragmentReturn;
	NSArray *_vertexArguments;
	NSArray *_fragmentArguments;
}

- (instancetype)initWithVertexPluginReturnData:(NSData *)vertexReturn
			    fragmentPluginReturnData:(NSData *)fragmentReturn
{
	self = [super init];
	if (self != nil) {
		_vertexReturn = [vertexReturn retain];
		_fragmentReturn = [fragmentReturn retain];
	}
	return self;
}

- (void)dealloc
{
	[_vertexReturn release];
	[_fragmentReturn release];
	[_vertexArguments release];
	[_fragmentArguments release];
	[super dealloc];
}

- (void)setVertexArguments:(NSArray *)vertex fragmentArguments:(NSArray *)fragment
{
	[_vertexArguments autorelease];
	_vertexArguments = [vertex copy];
	[_fragmentArguments autorelease];
	_fragmentArguments = [fragment copy];
}

- (NSArray *)vertexArguments
{
	return _vertexArguments;
}

- (NSArray *)fragmentArguments
{
	return _fragmentArguments;
}

/* The selectors gldDictionaryFromPluginReturnData asks for (gl-re/NOTES.md): the
 * fragment's plugin return data under both names it uses, and the vertex's. */
- (NSData *)fragmentPluginReturnData
{
	return _fragmentReturn;
}

- (NSData *)pluginReturnData
{
	return _fragmentReturn;
}

- (NSData *)vertexPluginReturnData
{
	return _vertexReturn;
}

- (BOOL)respondsToSelector:(SEL)aSelector
{
	if (aSelector == @selector(fragmentPluginReturnData) ||
	    aSelector == @selector(pluginReturnData) ||
	    aSelector == @selector(vertexPluginReturnData))
		return YES;
	return [super respondsToSelector:aSelector];
}

@end
