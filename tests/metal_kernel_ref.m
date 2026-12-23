/* tests/metal_kernel_ref.m — the reference: what this Mac's own GPU answers for the kernels
 * tests/air_kernel_host.c runs through the translator.
 *
 * usage: metal_kernel_ref FILE.metallib THREADS IN.bin OUTDIR FUNCTION...
 *
 * The same dispatch as air_kernel_host's: buffer 0 is IN.bin's bytes, buffer 1 is 1 << 18 zero
 * bytes, written to OUTDIR/FUNCTION.bin after THREADS threadgroups of one thread each. Metal's
 * API alone, offscreen: no window and no connection to WindowServer. Exit 2 says there is no
 * Metal device, exit 1 that something failed, in one line on stderr.
 *
 * SPDX-License-Identifier: MIT
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#define OUT_BYTES (1 << 18)

static int fail(NSString *what, NSError *error)
{
	fprintf(stderr, "metal_kernel_ref: %s: %s\n", what.UTF8String,
		error ? error.localizedDescription.UTF8String : "failed");
	return 1;
}

static int run(id<MTLDevice> device, id<MTLLibrary> library, id<MTLCommandQueue> queue,
	       NSString *name, NSUInteger threads, NSData *input, NSString *out)
{
	NSError *error = nil;
	id<MTLFunction> function = [library newFunctionWithName:name];
	if (!function)
		return fail([name stringByAppendingString:@": not in the library"], nil);
	id<MTLComputePipelineState> pipeline =
	    [device newComputePipelineStateWithFunction:function error:&error];
	if (!pipeline)
		return fail(name, error);
	id<MTLBuffer> in = [device newBufferWithBytes:input.bytes
					       length:input.length
					      options:MTLResourceStorageModeShared];
	id<MTLBuffer> result = [device newBufferWithLength:OUT_BYTES
						   options:MTLResourceStorageModeShared];
	id<MTLCommandBuffer> commands = [queue commandBuffer];
	id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];

	[encoder setComputePipelineState:pipeline];
	[encoder setBuffer:in offset:0 atIndex:0];
	[encoder setBuffer:result offset:0 atIndex:1];
	[encoder setThreadgroupMemoryLength:64 atIndex:0];
	[encoder dispatchThreadgroups:MTLSizeMake(threads, 1, 1)
		threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
	[encoder endEncoding];
	[commands commit];
	[commands waitUntilCompleted];
	if (commands.status != MTLCommandBufferStatusCompleted)
		return fail(name, commands.error);
	NSString *path = [out stringByAppendingPathComponent:[name stringByAppendingString:@".bin"]];
	if (![[NSData dataWithBytes:result.contents length:OUT_BYTES] writeToFile:path
									  options:0
									    error:&error])
		return fail(path, error);
	return 0;
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc < 6) {
			fprintf(stderr, "usage: %s FILE.metallib THREADS IN.bin OUTDIR FUNCTION...\n",
				argv[0]);
			return 1;
		}
		id<MTLDevice> device = MTLCreateSystemDefaultDevice();
		if (!device) {
			fprintf(stderr, "metal_kernel_ref: no Metal device\n");
			return 2;
		}
		NSError *error = nil;
		id<MTLLibrary> library =
		    [device newLibraryWithURL:[NSURL fileURLWithPath:@(argv[1])] error:&error];
		if (!library)
			return fail(@(argv[1]), error);
		NSData *input = [NSData dataWithContentsOfFile:@(argv[3]) options:0 error:&error];
		if (!input)
			return fail(@(argv[3]), error);
		id<MTLCommandQueue> queue = [device newCommandQueue];
		for (int i = 5; i < argc; i++)
			if (run(device, library, queue, @(argv[i]), strtoul(argv[2], NULL, 0), input,
				@(argv[4])))
				return 1;
		printf("%s\n", device.name.UTF8String);
	}
	return 0;
}
