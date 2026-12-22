/*
 * glcoreir_host.m — host test program for tools/gpu/metal/glcoreir.m.
 *
 * Two modes, one process each (the converter is Apple's private plugin and the study
 * found it does not tolerate repeated conversions of one blob in one process, so the
 * Python test runs one conversion per invocation):
 *
 *   glcoreir_host capture OUTDIR
 *     Makes a CGL context on this Mac, draws (a) a fixed-function glBegin triangle and
 *     (b) a GLSL 1.20 triangle, and captures what AppleMetalOpenGLRenderer hands Metal:
 *     each function's bitcodeData (by swizzling
 *     -[_MTLDevice newFunctionWithGLCoreIR:inputsDescription:functionType:] on this
 *     Mac's own device class, as build/scratch/gl-re/gltest.m does) and the fragment
 *     plugin data (by swizzling -[MTLRenderPipelineDescriptorInternal
 *     newSerializedFragmentDataWithFlags:options:]). Writes OUTDIR/<prog>-vertex.bin,
 *     <prog>-fragment.bin and <prog>-fragment-pd.bin and prints one CAPTURE line per
 *     file. Nothing Apple is committed: the blobs are generated at test time.
 *
 *   glcoreir_host convert BLOBFILE STAGE PDFILE OUTPREFIX
 *     Reads a captured blob, takes its GLCoreIR payload (dtv_glcoreir_payload), and
 *     converts it with dtv_glcoreir_to_air() — glcoreir.m is compiled into this program.
 *     STAGE is vertex or fragment; PDFILE is the captured serialized fragment data, or
 *     "-" for no plugin data (the vertex stage substitutes zeros itself). On success
 *     writes OUTPREFIX.air (and OUTPREFIX.plist when the converter returned plugin
 *     return data) and prints a CONVERT line with ok=1; on failure prints ok=0 with the
 *     converter's sentence. Exit status 0 on success, 1 on failure.
 *
 * SPDX-License-Identifier: MIT
 */

#define GL_SILENCE_DEPRECATION 1
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <dispatch/dispatch.h>
#import <objc/runtime.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl3.h>

#import "glcoreir.h"

static IMP orig_glcoreir, orig_serialize;

/* The captures, retained: an autoreleased capture dangles after the pool around the
 * draw drains, which is what crashed the study's first host test. */
static NSData *g_vertex, *g_fragment, *g_fragment_pd;
static unsigned g_vertex_count, g_fragment_count;
static NSString *g_prog;

static id
capture_glcoreir(id self, SEL _cmd, void *ir, id inputs, NSUInteger type)
{
	id function = ((id (*)(id, SEL, void *, id, NSUInteger))orig_glcoreir)(self, _cmd, ir,
								     inputs, type);
	NSData *bitcode = [[function performSelector:@selector(bitcodeData)] retain];

	if (type == 1) {
		g_vertex_count++;
		[g_vertex release];
		g_vertex = bitcode;
	} else if (type == 2) {
		g_fragment_count++;
		[g_fragment release];
		g_fragment = bitcode;
	} else {
		[bitcode release];
	}
	return function;
}

static id
capture_serialize(id self, SEL _cmd, uint64_t flags, uint64_t options)
{
	id serialized = ((id (*)(id, SEL, uint64_t, uint64_t))orig_serialize)(self, _cmd,
							      flags, options);

	/* Map the answer (a dispatch_data) to bytes and keep them; the swizzle must not
	 * call dtv_glcoreir_fragment_plugin_data here, which would re-enter this very
	 * method through the SPI. */
	if (serialized != nil && ![serialized isKindOfClass:[NSData class]]) {
		dispatch_data_t data = (dispatch_data_t)serialized;
		NSMutableData *bytes = [NSMutableData dataWithCapacity:dispatch_data_get_size(data)];

		dispatch_data_apply(data, ^bool(dispatch_data_t region, size_t offset,
						const void *buffer, size_t size) {
			(void)region;
			(void)offset;
			[bytes appendBytes:buffer length:size];
			return true;
		});
		[g_fragment_pd release];
		g_fragment_pd = [bytes retain];
	} else if (serialized != nil) {
		[g_fragment_pd release];
		g_fragment_pd = [serialized retain];
	}
	return serialized;
}

static BOOL
write_file(NSString *path, NSData *data)
{
	NSError *error = nil;
	BOOL ok = [data writeToFile:path options:NSDataWritingAtomic error:&error];

	if (!ok)
		fprintf(stderr, "glcoreir_host: %s: %s\n", [path UTF8String],
			[[error localizedDescription] UTF8String]);
	return ok;
}

static GLuint
compile_shader(GLenum type, const char *source)
{
	GLuint shader = glCreateShader(type);
	GLint ok = 0;

	glShaderSource(shader, 1, &source, NULL);
	glCompileShader(shader);
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[1024];
		glGetShaderInfoLog(shader, sizeof(log), NULL, log);
		fprintf(stderr, "glcoreir_host: shader compile: %s\n", log);
	}
	return shader;
}

enum { NO_CONTEXT = 77 };

/* One legacy-profile context with a 64x64 RGBA8 framebuffer, current. */
static CGLContextObj
make_context(void)
{
	CGLPixelFormatAttribute attributes[] = {
		kCGLPFAAccelerated,
		kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_Legacy,
		kCGLPFAColorSize, 24,
		0
	};
	CGLPixelFormatObj format;
	GLint count = 0;
	CGLContextObj context = NULL;
	GLuint framebuffer, renderbuffer;

	if (CGLChoosePixelFormat(attributes, &format, &count) != kCGLNoError || count == 0)
		return NULL;
	if (CGLCreateContext(format, NULL, &context) != kCGLNoError)
		return NULL;
	CGLDestroyPixelFormat(format);
	CGLSetCurrentContext(context);
	glGenFramebuffers(1, &framebuffer);
	glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
	glGenRenderbuffers(1, &renderbuffer);
	glBindRenderbuffer(GL_RENDERBUFFER, renderbuffer);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 64, 64);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER,
				  renderbuffer);
	glViewport(0, 0, 64, 64);
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	return context;
}

static void
draw_fixed_function(void)
{
	extern void glBegin(GLenum);
	extern void glEnd(void);
	extern void glColor3f(float, float, float);
	extern void glVertex2f(float, float);
	CGLContextObj context = make_context();
	uint8_t pixel[4] = { 0, 0, 0, 0 };

	if (context == NULL) {
		fprintf(stderr, "glcoreir_host: no legacy CGL context\n");
		return;
	}
	glBegin(GL_TRIANGLES);
	glColor3f(1, 0.5, 0.25);
	glVertex2f(-1, -1);
	glVertex2f(1, -1);
	glVertex2f(0, 1);
	glEnd();
	glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
	printf("DRAW prog=ff pixel=%d,%d,%d,%d\n", pixel[0], pixel[1], pixel[2], pixel[3]);
	CGLSetCurrentContext(NULL);
	CGLDestroyContext(context);
}

static void
draw_glsl120(void)
{
	static const char *vertex_source =
	    "attribute vec2 p; varying vec4 c; "
	    "void main(){ c=vec4(p,0.5,1.0); gl_Position=vec4(p,0.0,1.0); }";
	static const char *fragment_source =
	    "varying vec4 c; void main(){ gl_FragColor = c*0.75; }";
	CGLContextObj context = make_context();
	GLuint program, vao, buffer;
	uint8_t pixel[4] = { 0, 0, 0, 0 };
	float vertices[] = { -1, -1, 1, -1, 0, 1 };

	if (context == NULL) {
		fprintf(stderr, "glcoreir_host: no legacy CGL context\n");
		return;
	}
	program = glCreateProgram();
	glAttachShader(program, compile_shader(GL_VERTEX_SHADER, vertex_source));
	glAttachShader(program, compile_shader(GL_FRAGMENT_SHADER, fragment_source));
	glBindAttribLocation(program, 0, "p");
	glLinkProgram(program);
	glUseProgram(program);
	glGenVertexArrays(1, &vao);
	glBindVertexArray(vao);
	glGenBuffers(1, &buffer);
	glBindBuffer(GL_ARRAY_BUFFER, buffer);
	glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
	printf("DRAW prog=glsl120 pixel=%d,%d,%d,%d\n", pixel[0], pixel[1], pixel[2], pixel[3]);
	CGLSetCurrentContext(NULL);
	CGLDestroyContext(context);
}

static int
capture(const char *outdir)
{
	CGLContextObj probe = make_context();

	/* a virtual machine with no GPU: 77 says "nothing to test here", never "failed" */
	if (probe == NULL) {
		fprintf(stderr, "glcoreir_host: no legacy CGL context\n");
		return NO_CONTEXT;
	}
	CGLSetCurrentContext(NULL);
	CGLDestroyContext(probe);
	Method method;
	NSString *dir = [NSString stringWithUTF8String:outdir];
	struct { const char *prog; void (*draw)(void); } programs[] = {
		{ "ff", draw_fixed_function },
		{ "glsl120", draw_glsl120 },
	};
	unsigned i;
	int failures = 0;

	method = class_getInstanceMethod(objc_getClass("_MTLDevice"),
	    sel_registerName("newFunctionWithGLCoreIR:inputsDescription:functionType:"));
	if (method == NULL) {
		fprintf(stderr, "glcoreir_host: _MTLDevice has no newFunctionWithGLCoreIR:...\n");
		return 1;
	}
	orig_glcoreir = method_setImplementation(method, (IMP)capture_glcoreir);
	method = class_getInstanceMethod(objc_getClass("MTLRenderPipelineDescriptorInternal"),
	    sel_registerName("newSerializedFragmentDataWithFlags:options:"));
	if (method == NULL) {
		fprintf(stderr, "glcoreir_host: no newSerializedFragmentDataWithFlags:options:\n");
		return 1;
	}
	orig_serialize = method_setImplementation(method, (IMP)capture_serialize);

	for (i = 0; i < sizeof(programs) / sizeof(programs[0]); i++) {
		NSString *base;
		uint32_t tag;

		g_prog = [NSString stringWithUTF8String:programs[i].prog];
		[g_vertex release]; g_vertex = nil; g_vertex_count = 0;
		[g_fragment release]; g_fragment = nil; g_fragment_count = 0;
		[g_fragment_pd release]; g_fragment_pd = nil;
		programs[i].draw();
		base = [dir stringByAppendingPathComponent:g_prog];
		if (g_vertex == nil || g_fragment == nil || g_fragment_pd == nil) {
			fprintf(stderr, "glcoreir_host: %s: captured vertex=%p fragment=%p pd=%p\n",
				programs[i].prog, (void *)g_vertex,
				(void *)g_fragment, (void *)g_fragment_pd);
			failures++;
			continue;
		}
		if (g_vertex_count != 1 || g_fragment_count != 1) {
			fprintf(stderr, "glcoreir_host: %s: %u vertex and %u fragment functions, "
				"expected one of each\n", programs[i].prog,
				g_vertex_count, g_fragment_count);
			failures++;
		}
		tag = dtv_glcoreir_tag(g_vertex);
		if (write_file([base stringByAppendingString:@"-vertex.bin"], g_vertex))
			printf("CAPTURE prog=%s stage=vertex file=%s-vertex.bin bytes=%lu tag=%u\n",
				programs[i].prog, [base UTF8String],
				(unsigned long)[g_vertex length], tag);
		else
			failures++;
		tag = dtv_glcoreir_tag(g_fragment);
		if (write_file([base stringByAppendingString:@"-fragment.bin"], g_fragment))
			printf("CAPTURE prog=%s stage=fragment file=%s-fragment.bin bytes=%lu tag=%u\n",
				programs[i].prog, [base UTF8String],
				(unsigned long)[g_fragment length], tag);
		else
			failures++;
		if (write_file([base stringByAppendingString:@"-fragment-pd.bin"], g_fragment_pd))
			printf("CAPTURE prog=%s stage=fragment-pd file=%s-fragment-pd.bin bytes=%lu\n",
				programs[i].prog, [base UTF8String],
				(unsigned long)[g_fragment_pd length]);
		else
			failures++;
	}
	return failures == 0 ? 0 : 1;
}

static NSData *
read_file(const char *path)
{
	NSString *name = [NSString stringWithUTF8String:path];
	NSError *error = nil;
	NSData *data = [NSData dataWithContentsOfFile:name options:0 error:&error];

	if (data == nil)
		fprintf(stderr, "glcoreir_host: %s: %s\n", path,
			[[error localizedDescription] UTF8String]);
	return data;
}

static int
convert(const char *blobpath, const char *stage, const char *pdpath, const char *outprefix)
{
	BOOL fragment = strcmp(stage, "fragment") == 0;
	NSData *blob = read_file(blobpath);
	NSData *pd = nil;
	NSData *payload, *air, *ret = nil;
	BOOL stripped = NO;
	uint32_t tag;
	char why[512] = { 0 };
	NSString *prefix = [NSString stringWithUTF8String:outprefix];

	if (blob == nil)
		return 1;
	if (strcmp(pdpath, "-") != 0) {
		pd = read_file(pdpath);
		if (pd == nil)
			return 1;
	}
	tag = dtv_glcoreir_tag(blob);
	payload = dtv_glcoreir_payload(blob, &stripped);
	air = dtv_glcoreir_to_air(payload, fragment, pd, &ret, why, sizeof(why));
	if (air == nil) {
		printf("CONVERT file=%s stage=%s tag=%u in=%lu stripped=%d ok=0 why=%s\n",
			blobpath, stage, tag, (unsigned long)[blob length], (int)stripped,
			why[0] != '\0' ? why : "(no sentence)");
		return 1;
	}
	if (!write_file([prefix stringByAppendingString:@".air"], air))
		return 1;
	if (ret != nil && !write_file([prefix stringByAppendingString:@".plist"], ret))
		return 1;
	printf("CONVERT file=%s stage=%s tag=%u in=%lu stripped=%d out=%lu ret=%lu ok=1\n",
		blobpath, stage, tag, (unsigned long)[blob length], (int)stripped,
		(unsigned long)[air length], (unsigned long)(ret != nil ? [ret length] : 0));
	return 0;
}

int
main(int argc, char **argv)
{
	int status;

	@autoreleasepool {
		if (argc >= 3 && strcmp(argv[1], "capture") == 0)
			status = capture(argv[2]);
		else if (argc >= 6 && strcmp(argv[1], "convert") == 0)
			status = convert(argv[2], argv[3], argv[4], argv[5]);
		else {
			fprintf(stderr, "usage: %s capture OUTDIR\n"
				"       %s convert BLOBFILE vertex|fragment PDFILE|- OUTPREFIX\n",
				argv[0], argv[0]);
			status = 2;
		}
	}
	return status;
}
