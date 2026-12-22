/*
 * glcoreir.h — convert Apple's GLCoreIR function blobs to AIR with Apple's own converter.
 *
 * macOS's OpenGL over Metal (AppleMetalOpenGLRenderer, used when dtvgl=1 names this
 * accelerator) makes its shader functions with
 * -newFunctionWithGLCoreIR:inputsDescription:functionType:. Their -bitcodeData is not LLVM
 * bitcode but a serialized "GLCoreIR" blob whose first u32 is a tag: 0 or 0x0B17C0DE for
 * bitcode, 1 fixed-function vertex state, 2 fixed-function fragment state, 3 serialized
 * GLSL IR, 4 ARB program. Apple ships the converter in-process:
 * libGLDPlugin32023.dylib's oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData
 * turns the blob into an LLVM module (AIR) over a context of GPUCompiler's libLLVM.dylib.
 * This file is that call, plus the small reflection object the renderer reads the
 * converter's plugin return data back out of.
 *
 * Everything here is lazy and in-process: nothing is linked, the two dylibs are dlopen()ed
 * on first use, and a failure answers nil with a sentence rather than taking the process
 * down. Study: build/scratch/gl-re/NOTES.md.
 *
 * SPDX-License-Identifier: MIT
 */

#import <Foundation/Foundation.h>

/* The tag of a function's bitcodeData: the first u32 of the GLCoreIR payload (1..4 are
 * GLCoreIR; 0 and 0x0B17C0DE are bitcode and answer 0 here, as does a blob too short to
 * hold a tag). Apple hands the blob to -newFunctionWithGLCoreIR: with a u32 length in
 * front; -bitcodeData on the macOS 27 host drops it, and this looks past it either way. */
uint32_t dtv_glcoreir_tag(NSData *bitcodeData);

/* The GLCoreIR payload of a function's bitcodeData: the bytes from the tag on, without
 * Apple's u32 length when -bitcodeData still carries it (*stripped, when non-NULL, says
 * so). nil when the blob is too short to hold a tag. This does not judge whether the blob
 * is GLCoreIR at all — dtv_glcoreir_tag and the caller's bitcodeType check do that. */
NSData *dtv_glcoreir_payload(NSData *bitcodeData, BOOL *stripped);

/* The plugin data the fragment stage must be converted with: the render pipeline
 * descriptor's own serialized fragment data, from the SPI
 * -newSerializedFragmentDataWithFlags:options: (flags 0x21c, options 0, as
 * AppleMetalOpenGLRenderer passes them). nil when the descriptor does not answer the
 * selector. The vertex stage takes no plugin data (dtv_glcoreir_to_air substitutes
 * zeros). */
NSData *dtv_glcoreir_fragment_plugin_data(id renderPipelineDescriptor);

/* Convert one function's GLCoreIR payload to AIR with Apple's own converter. `blob` is
 * the payload (dtv_glcoreir_payload), `fragment` selects the stage, `pluginData` is the
 * fragment stage's serialized fragment data (nil for the vertex stage: 16 zero bytes are
 * substituted — a NULL plugin data pointer crashes the converter). The plugin data is
 * copied into a zero-padded buffer before the call: the converter reads past the length
 * it is handed, and an unpadded buffer makes the outcome depend on the heap (see
 * glcoreir.m). On success returns the module written out as bitcode (in its 0x0B17C0DE
 * wrapper, which the translator reads) and, when `pluginReturn` is non-NULL, the
 * converter's plugin return data (a binary plist) for the reflection object. On any
 * failure returns nil and writes a sentence into `why`. A fresh LLVM context per call;
 * the module, the bitcode buffer and the context are all disposed before returning. */
NSData *dtv_glcoreir_to_air(NSData *blob, BOOL fragment, NSData *pluginData,
			    NSData **pluginReturn, char *why, size_t whylen);

/* The reflection AppleMetalOpenGLRenderer reads the converter's plugin return data out
 * of: -newRenderPipelineStateWithDescriptor:options:reflection:error: hands it one object
 * per GLCoreIR pipeline, and gldDictionaryFromPluginReturnData asks it for
 * fragmentPluginReturnData / pluginReturnData (and vertexPluginReturnData). Any other
 * selector is answered nil rather than raising, because the renderer's full list of
 * questions is not written down anywhere. */
/* An object that answers nil or zero to what it does not know, instead of raising. */
@interface DtvGLAnswers : NSObject
@end

/* One argument of a function, with what AppleMetalOpenGLRenderer's processReflection asks of
 * MTLArgument: -isActive, -type (0 is a buffer), -name and -index. -bufferDataType is answered 0,
 * which is not a structure: the renderer then does not look for textures in the buffer. */
@interface DtvGLArgument : DtvGLAnswers
- (instancetype)initWithName:(const char *)name type:(NSUInteger)type index:(NSUInteger)index
			size:(NSUInteger)size active:(BOOL)active;
@end

@interface DtvGLCoreIRReflection : DtvGLAnswers
- (instancetype)initWithVertexPluginReturnData:(NSData *)vertexReturn
			    fragmentPluginReturnData:(NSData *)fragmentReturn;
/* The functions' arguments (DtvGLArgument). The renderer binds its uniforms, the matrices among
 * them, at the index of the buffer named "uniform_buffer" and binds none when no argument has that
 * name: every draw of Grapher's 3D view then lacked buffer 0 (m27-hw-110). */
- (void)setVertexArguments:(NSArray *)vertex fragmentArguments:(NSArray *)fragment;
@end
