/* tests/stitchable_ref.m — the reference: what Apple's own Metal device answers for the
 * [[stitchable]] functions Core Image compiles from CIKL, on a real GPU.
 *
 * Built and run by tests/test_stitchable.py on an arm64 Mac. It swizzles
 * -newLibraryWithSource:options:error: on the device's class to capture the Metal source
 * Core Image generates, calls +[CIColorKernel kernelWithString:] (and +[CIKernel
 * kernelWithString:], +[CIWarpKernel kernelWithString:]) with a few kernels, and for every
 * captured library prints, for each function: functionType, returnType.dataType, and per
 * argument name, type, index, dataTypeDescription.dataType, and for structs typeName and
 * each member's name/dataType, plus the bitcodeData length. It also writes each function's
 * bitcodeData to a file next to the output, so the host-side builder (tools/gpu/metal/
 * stitchable.m) can be run over the same bytes and its answers compared field by field.
 *
 * Usage: stitchable_ref OUTDIR
 *   OUTDIR/received_N.metal   the Metal source of the N'th captured library
 *   OUTDIR/func_N_M.air       the bitcodeData of function M of library N
 *   stdout                    one line per field, parsed by the test
 *
 * SPDX-License-Identifier: MIT
 */

#define CI_SILENCE_GL_DEPRECATION 1
#import <CoreImage/CoreImage.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

static NSMutableArray<NSString *> *g_sources = nil;
static NSMutableArray<id<MTLLibrary>> *g_libraries = nil;
static NSString *g_outDir = nil;

/* The swizzled -newLibraryWithSource:options:error:: record the source, call through. */
static id (*g_orig_newLibraryWithSource)(id, SEL, NSString *, id, NSError **) = NULL;

static id rw_capture_newLibraryWithSource(id self, SEL cmd, NSString *source, id options,
					  NSError **error)
{
	id lib = g_orig_newLibraryWithSource(self, cmd, source, options, error);
	if (lib != nil) {
		[g_sources addObject:source];
		[g_libraries addObject:lib];
	}
	return lib;
}

static void swizzle_capture(void)
{
	id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
	if (dev == nil) {
		fprintf(stderr, "no Metal device\n");
		exit(1);
	}
	Class cls = object_getClass(dev);
	SEL sel = @selector(newLibraryWithSource:options:error:);
	Method m = class_getInstanceMethod(cls, sel);
	if (m == NULL) {
		fprintf(stderr, "cannot find newLibraryWithSource:options:error:\n");
		exit(1);
	}
	g_orig_newLibraryWithSource = (void *)method_getImplementation(m);
	method_setImplementation(m, (IMP)rw_capture_newLibraryWithSource);
}

/* Dump an MTLType-ish object: dataType, and for structs typeName + members. */
static void dump_type(id type, NSString *prefix)
{
	if (type == nil) {
		printf("%s=nil\n", prefix.UTF8String);
		return;
	}
	NSUInteger dt =
	    ((NSUInteger (*)(id, SEL))objc_msgSend)(type, @selector(dataType));
	printf("%s.dataType=%lu\n", prefix.UTF8String, (unsigned long)dt);
	if (dt == 1 /* MTLDataTypeStruct */) {
		NSString *tn =
		    ((NSString * (*)(id, SEL))objc_msgSend)(type, @selector(typeName));
		printf("%s.typeName=%s\n", prefix.UTF8String,
		       tn ? tn.UTF8String : "(nil)");
		id members =
		    ((id (*)(id, SEL))objc_msgSend)(type, @selector(members));
		if (members != nil) {
			NSUInteger n = ((NSUInteger (*)(id, SEL))objc_msgSend)(
			    members, @selector(count));
			printf("%s.memberCount=%lu\n", prefix.UTF8String,
			       (unsigned long)n);
			for (NSUInteger i = 0; i < n; i++) {
				id mem = ((id (*)(id, SEL, NSUInteger))objc_msgSend)(
				    members, @selector(objectAtIndexedSubscript:), i);
				NSString *mname = ((NSString * (*)(id, SEL))objc_msgSend)(
					mem, @selector(name));
				/* MTLStructMember answers dataType directly (its
				 * -type is a later addition the internal class
				 * may not carry). */
				NSUInteger mdt = ((NSUInteger (*)(id, SEL))objc_msgSend)(
					mem, @selector(dataType));
				printf("%s.member[%lu].name=%s\n", prefix.UTF8String,
				       (unsigned long)i,
				       mname ? mname.UTF8String : "(nil)");
				printf("%s.member[%lu].dataType=%lu\n",
				       prefix.UTF8String, (unsigned long)i,
				       (unsigned long)mdt);
				/* also try -type for the member's MTLType */
				if ([mem respondsToSelector:@selector(type)]) {
					id mtype = ((id (*)(id, SEL))objc_msgSend)(
						mem, @selector(type));
					if (mtype != nil) {
						dump_type(mtype,
							  [NSString stringWithFormat:
								  @"%s.member[%lu].type",
								  prefix.UTF8String,
								  (unsigned long)i]);
					}
				}
			}
		}
	}
}

static void dump_function(id<MTLFunction> fn, NSUInteger libIdx, NSUInteger fnIdx)
{
	NSString *name = [fn name];
	NSString *base = [NSString stringWithFormat:@"func[%lu][%lu]",
					  (unsigned long)libIdx,
					  (unsigned long)fnIdx];
	printf("%s.name=%s\n", base.UTF8String, name ? name.UTF8String : "(nil)");

	NSUInteger ftype =
	    ((NSUInteger (*)(id, SEL))objc_msgSend)(fn, @selector(functionType));
	printf("%s.functionType=%lu\n", base.UTF8String, (unsigned long)ftype);

	/* returnType: an MTLType */
	id retType = ((id (*)(id, SEL))objc_msgSend)(fn, @selector(returnType));
	dump_type(retType, [base stringByAppendingString:@".returnType"]);

	/* arguments */
	NSArray *args =
	    ((NSArray * (*)(id, SEL))objc_msgSend)(fn, @selector(arguments));
	NSUInteger nargs = args ? [args count] : 0;
	printf("%s.argumentCount=%lu\n", base.UTF8String, (unsigned long)nargs);
	for (NSUInteger i = 0; i < nargs; i++) {
		id arg = [args objectAtIndexedSubscript:i];
		NSString *prefix =
		    [NSString stringWithFormat:@"%s.arg[%lu]", base.UTF8String,
					     (unsigned long)i];
		NSString *aname =
		    ((NSString * (*)(id, SEL))objc_msgSend)(arg, @selector(name));
		NSUInteger atype =
		    ((NSUInteger (*)(id, SEL))objc_msgSend)(arg, @selector(type));
		NSUInteger aindex =
		    ((NSUInteger (*)(id, SEL))objc_msgSend)(arg, @selector(index));
		printf("%s.name=%s\n", prefix.UTF8String,
		       aname ? aname.UTF8String : "(nil)");
		printf("%s.type=%lu\n", prefix.UTF8String, (unsigned long)atype);
		printf("%s.index=%lu\n", prefix.UTF8String, (unsigned long)aindex);

		/* dataTypeDescription: an MTLDataTypeDescription; .dataType is
		 * an MTLDataType (NSUInteger), and for structs the description
		 * itself answers typeName/members. */
		id dtd = ((id (*)(id, SEL))objc_msgSend)(
		    arg, @selector(dataTypeDescription));
		if (dtd == nil) {
			printf("%s.dataTypeDescription=nil\n", prefix.UTF8String);
		} else {
			NSUInteger dtval = ((NSUInteger (*)(id, SEL))objc_msgSend)(
			    dtd, @selector(dataType));
			printf("%s.dataTypeDescription.dataType=%lu\n",
			       prefix.UTF8String, (unsigned long)dtval);
			if (dtval == 1 /* struct */) {
				dump_type(dtd, [prefix
					       stringByAppendingString:
						       @".dataTypeDescription"]);
			}
		}
	}

	/* bitcodeData */
	NSData *bc =
	    ((NSData * (*)(id, SEL))objc_msgSend)(fn, @selector(bitcodeData));
	NSUInteger bclen = bc ? [bc length] : 0;
	printf("%s.bitcodeLength=%lu\n", base.UTF8String, (unsigned long)bclen);
	if (bc != nil && bclen > 0 && g_outDir != nil) {
		NSString *path = [g_outDir
		    stringByAppendingPathComponent:
			    [NSString stringWithFormat:@"func_%lu_%lu.air",
						       (unsigned long)libIdx,
						       (unsigned long)fnIdx]];
		[bc writeToFile:path atomically:YES];
	}
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc < 2) {
			fprintf(stderr, "usage: %s OUTDIR\n", argv[0]);
			return 1;
		}
		g_outDir = [NSString stringWithUTF8String:argv[1]];
		g_sources = [[NSMutableArray alloc] init];
		g_libraries = [[NSMutableArray alloc] init];

		swizzle_capture();

		printf("=== kernel 1: clampAlpha (CIColorKernel) ===\n");
		CIColorKernel *k1 = [CIColorKernel kernelWithString:
			@"kernel vec4 clampAlpha(__sample s) { "
			@"return vec4(s.rgb, clamp(s.a, 0.0, 1.0)); }"];
		printf("kernel1=%s\n", k1 ? "made" : "nil");

		printf("=== kernel 2: general (CIKernel) ===\n");
		CIKernel *k2 = [CIKernel kernelWithString:
			@"kernel vec4 generalKernel(__sample s, float threshold, "
			@"vec4 tint) { "
			@"  vec4 c = s.rgba; "
			@"  return c.a > threshold ? c * tint : vec4(0.0); "
			@"}"];
		printf("kernel2=%s\n", k2 ? "made" : "nil");

		printf("=== kernel 3: warp (CIWarpKernel) ===\n");
		CIWarpKernel *k3 = [CIWarpKernel kernelWithString:
			@"kernel vec2 warpKernel(vec2 p, float scale) { "
			@"  return p * scale; "
			@"}"];
		printf("kernel3=%s\n", k3 ? "made" : "nil");

		printf("=== kernel 4: colorShift (CIColorKernel) ===\n");
		CIColorKernel *k4 = [CIColorKernel kernelWithString:
			@"kernel vec4 colorShift(__sample s, vec3 offset) { "
			@"  return vec4(s.rgb + offset, s.a); "
			@"}"];
		printf("kernel4=%s\n", k4 ? "made" : "nil");

		printf("=== captured %lu libraries ===\n",
		       (unsigned long)[g_libraries count]);
		for (NSUInteger li = 0; li < [g_libraries count]; li++) {
			NSString *src = [g_sources objectAtIndexedSubscript:li];
			if (g_outDir != nil) {
				NSString *path = [g_outDir
				    stringByAppendingPathComponent:
					    [NSString stringWithFormat:
							     @"received_%lu.metal",
							     (unsigned long)li]];
				[src writeToFile:path atomically:YES
					  encoding:NSUTF8StringEncoding
					     error:nil];
			}
			printf("--- library[%lu] source (%lu chars) ---\n",
			       (unsigned long)li,
			       (unsigned long)[src length]);
			id<MTLLibrary> lib =
			    [g_libraries objectAtIndexedSubscript:li];
			NSArray<NSString *> *names = [lib functionNames];
			printf("library[%lu].functionCount=%lu\n",
			       (unsigned long)li, (unsigned long)[names count]);
			for (NSUInteger fi = 0; fi < [names count]; fi++) {
				id<MTLFunction> fn = [lib
				    newFunctionWithName:
					    [names objectAtIndexedSubscript:fi]];
				if (fn != nil) {
					dump_function(fn, li, fi);
				}
			}
		}
	}
	return 0;
}
