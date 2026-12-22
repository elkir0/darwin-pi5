/*
 * gl_reflection_host.m: what tools/gpu/metal/glcoreir.m answers AppleMetalOpenGLRenderer's
 * processReflection about a pipeline's arguments. Foundation only: no Metal device, no window.
 *
 * SPDX-License-Identifier: MIT
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>

#import "glcoreir.h"

static int failures;

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); failures++; } } while (0)

static unsigned long
ask(id object, const char *selector)
{
	return ((unsigned long (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector));
}

int
main(void)
{
	@autoreleasepool {
		DtvGLCoreIRReflection *told = [[DtvGLCoreIRReflection alloc]
		    initWithVertexPluginReturnData:nil fragmentPluginReturnData:[NSData data]];
		DtvGLArgument *uniforms = [[DtvGLArgument alloc] initWithName:"vs_uniform_buffer" type:0
									index:3 size:64 active:YES];
		DtvGLArgument *unread = [[DtvGLArgument alloc] initWithName:"" type:2 index:1 size:0 active:NO];
		DtvGLArgument *bad = [[DtvGLArgument alloc] initWithName:"\xff" type:3 index:0 size:0 active:YES];

		CHECK(ask(told, "vertexArguments") == 0);   /* before anyone said them */
		[told setVertexArguments:@[ uniforms, unread ] fragmentArguments:@[]];
		CHECK([(NSArray *)ask(told, "vertexArguments") count] == 2);
		CHECK([(NSArray *)ask(told, "fragmentArguments") count] == 0);
		CHECK((void *)ask(told, "fragmentArguments") != NULL);

		/* what the renderer reads of each, in its order */
		CHECK((ask(uniforms, "isActive") & 1) == 1);
		CHECK(ask(uniforms, "type") == 0);
		CHECK(ask(uniforms, "bufferDataType") == 0);   /* it asks this one too: raising ended Grapher */
		CHECK([(NSString *)ask(uniforms, "name") isEqualToString:@"vs_uniform_buffer"]);
		CHECK(ask(uniforms, "index") == 3);
		CHECK(ask(uniforms, "bufferDataSize") == 64);
		CHECK((ask(unread, "isActive") & 1) == 0);
		CHECK(ask(unread, "type") == 2);
		CHECK([(NSString *)ask(bad, "name") isEqualToString:@""]);

		/* and a question nobody has written down */
		CHECK(ask(uniforms, "dtvNeverHeardOf") == 0);
		CHECK(ask(told, "dtvNeverHeardOf") == 0);
	}
	printf("failures %d\n", failures);
	return failures != 0;
}
