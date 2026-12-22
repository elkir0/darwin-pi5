/* tools/gpu/metal/stitchable.m — see stitchable.h.
 *
 * The AIR of a [[stitchable]] function carries its reflection in the air.visible named
 * metadata: one entry per visible function, each {function, output, inputs, stitching},
 * where stitching is !{!"air.stitching_info", return_stitching_type, arg0, arg1, ...}
 * and each argument is !{!"air.stitching_argument", stitching_type, !"name"}. A
 * stitching_type wraps a type descriptor: air.float_type (scalar), air.vector_type
 * (element type + count), air.struct_type (type name + air.record_field members).
 *
 * Read with Apple's libLLVM.dylib through the LLVM-C API, dlopen()ed once under a lock;
 * the library is in the dyld shared cache on the systems this bundle runs on, at the
 * GPUCompiler.framework path below. No LLVM header is included: the handful of functions
 * used are declared here with their C signatures.
 *
 * SPDX-License-Identifier: MIT
 */

#import "stitchable.h"

#import <dlfcn.h>
#import <objc/runtime.h>

/* ------------------------------------------------------------------ */
/* libLLVM.dylib, loaded once                                          */
/* ------------------------------------------------------------------ */

#define DTV_LLVM_PATH \
	"/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib"

/* LLVMValueKind values used here (llvm-c/Core.h). */
#define DTV_LLVM_CONSTANT_INT 18
#define DTV_LLVM_MD_AS_VALUE 22

static struct {
	void *handle;
	void *(*context_create)(void);
	void (*context_dispose)(void *);
	void *(*memory_buffer_create)(const char *, size_t, const char *, int);
	int (*parse_bitcode)(void *, void *, void **);
	void (*dispose_module)(void *);
	unsigned (*named_md_num_operands)(void *, const char *);
	void (*named_md_operands)(void *, const char *, void **);
	unsigned (*md_node_num_operands)(void *);
	void (*md_node_operands)(void *, void **);
	int (*value_kind)(void *);
	unsigned long long (*const_int_get_zext)(void *);
	char *(*print_value_to_string)(void *);
	const char *(*value_name)(void *);
	void (*dispose_message)(char *);
} llvm;

static BOOL
dtv_llvm_load(void)
{
	static BOOL tried;
	static BOOL ok;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		tried = YES;
		llvm.handle = dlopen(DTV_LLVM_PATH, RTLD_LAZY | RTLD_LOCAL);
		if (llvm.handle == NULL) {
			return;
		}
		llvm.context_create = dlsym(llvm.handle, "LLVMContextCreate");
		llvm.context_dispose = dlsym(llvm.handle, "LLVMContextDispose");
		llvm.memory_buffer_create =
		    dlsym(llvm.handle, "LLVMCreateMemoryBufferWithMemoryRange");
		llvm.parse_bitcode = dlsym(llvm.handle, "LLVMParseBitcodeInContext2");
		llvm.dispose_module = dlsym(llvm.handle, "LLVMDisposeModule");
		llvm.named_md_num_operands =
		    dlsym(llvm.handle, "LLVMGetNamedMetadataNumOperands");
		llvm.named_md_operands =
		    dlsym(llvm.handle, "LLVMGetNamedMetadataOperands");
		llvm.md_node_num_operands =
		    dlsym(llvm.handle, "LLVMGetMDNodeNumOperands");
		llvm.md_node_operands = dlsym(llvm.handle, "LLVMGetMDNodeOperands");
		llvm.value_kind = dlsym(llvm.handle, "LLVMGetValueKind");
		llvm.const_int_get_zext =
		    dlsym(llvm.handle, "LLVMConstIntGetZExtValue");
		llvm.print_value_to_string =
		    dlsym(llvm.handle, "LLVMPrintValueToString");
		llvm.value_name = dlsym(llvm.handle, "LLVMGetValueName");
		llvm.dispose_message = dlsym(llvm.handle, "LLVMDisposeMessage");
		ok = llvm.context_create != NULL && llvm.memory_buffer_create != NULL &&
		    llvm.parse_bitcode != NULL && llvm.named_md_num_operands != NULL &&
		    llvm.named_md_operands != NULL &&
		    llvm.md_node_num_operands != NULL &&
		    llvm.md_node_operands != NULL && llvm.value_kind != NULL &&
		    llvm.const_int_get_zext != NULL &&
		    llvm.print_value_to_string != NULL && llvm.value_name != NULL &&
		    llvm.dispose_message != NULL;
	});
	(void)tried;
	return ok;
}

/* ------------------------------------------------------------------ */
/* Metadata reading helpers                                            */
/* ------------------------------------------------------------------ */

/* The operands of a metadata node, as a malloc()ed array of `count` entries; NULL
 * entries are the node's null operands. NULL when V is not a node. */
static void **
dtv_md_operands(void *v, unsigned *count)
{
	unsigned n = llvm.md_node_num_operands(v);
	void **ops;

	if (n == 0) {
		return NULL;
	}
	ops = calloc(n, sizeof(void *));
	if (ops == NULL) {
		return NULL;
	}
	llvm.md_node_operands(v, ops);
	*count = n;
	return ops;
}

/* The C string of an MDString operand, from its printed form (!"text"); NULL when the
 * operand is not an MDString. LLVMGetAsString does not answer MDString-as-value, so
 * the printed form is parsed. */
static char *
dtv_md_string(void *v)
{
	char *printed, *out, *end;
	const char *p;
	size_t len;

	if (v == NULL || llvm.value_kind(v) != DTV_LLVM_MD_AS_VALUE) {
		return NULL;
	}
	printed = llvm.print_value_to_string(v);
	if (printed == NULL) {
		return NULL;
	}
	p = strstr(printed, "!\"");
	if (p == NULL) {
		llvm.dispose_message(printed);
		return NULL;
	}
	p += 2;
	end = strchr(p, '"');
	if (end == NULL) {
		llvm.dispose_message(printed);
		return NULL;
	}
	len = (size_t)(end - p);
	out = malloc(len + 1);
	if (out != NULL) {
		memcpy(out, p, len);
		out[len] = '\0';
	}
	llvm.dispose_message(printed);
	return out;
}

/* The unsigned value of a ConstantInt operand; 0 when it is not one. */
static unsigned long long
dtv_md_int(void *v)
{
	if (v == NULL || llvm.value_kind(v) != DTV_LLVM_CONSTANT_INT) {
		return 0;
	}
	return llvm.const_int_get_zext(v);
}

/* ------------------------------------------------------------------ */
/* The objects Core Image reads                                        */
/* ------------------------------------------------------------------ */

/* An MTLType: answers -dataType, and for a struct -typeName and -members. */
@interface DtvStitchableType : NSObject {
	NSUInteger _dataType;
	NSString *_typeName;
	NSArray *_members;
}
- (instancetype)initWithDataType:(NSUInteger)dataType
			    typeName:(NSString *)typeName
			     members:(NSArray *)members;
@end

@implementation DtvStitchableType
- (instancetype)initWithDataType:(NSUInteger)dataType
			    typeName:(NSString *)typeName
			     members:(NSArray *)members
{
	self = [super init];
	if (self != nil) {
		_dataType = dataType;
		_typeName = [typeName copy];
		_members = [members retain];
	}
	return self;
}
- (NSUInteger)dataType
{
	return _dataType;
}
- (NSString *)typeName
{
	return _typeName;
}
- (NSArray *)members
{
	return _members;
}
- (void)dealloc
{
	[_typeName release];
	[_members release];
	[super dealloc];
}
@end

/* One member of a struct type: answers -name, -dataType, -index and -offset. */
@interface DtvStitchableMember : NSObject {
	NSString *_name;
	NSUInteger _dataType;
	NSUInteger _index;
	NSUInteger _offset;
}
- (instancetype)initWithName:(NSString *)name
		    dataType:(NSUInteger)dataType
			   index:(NSUInteger)index
			  offset:(NSUInteger)offset;
@end

@implementation DtvStitchableMember
- (instancetype)initWithName:(NSString *)name
		    dataType:(NSUInteger)dataType
			   index:(NSUInteger)index
			  offset:(NSUInteger)offset
{
	self = [super init];
	if (self != nil) {
		_name = [name copy];
		_dataType = dataType;
		_index = index;
		_offset = offset;
	}
	return self;
}
- (NSString *)name
{
	return _name;
}
- (NSUInteger)dataType
{
	return _dataType;
}
- (NSUInteger)index
{
	return _index;
}
- (NSUInteger)offset
{
	return _offset;
}
- (void)dealloc
{
	[_name release];
	[super dealloc];
}
@end

/* An MTLArgument: answers -name, -type, -index and -dataTypeDescription. */
@interface DtvStitchableArgument : NSObject {
	NSString *_name;
	NSUInteger _type;
	NSUInteger _index;
	DtvStitchableType *_description;
}
- (instancetype)initWithName:(NSString *)name
			    type:(NSUInteger)type
			   index:(NSUInteger)index
		     description:(DtvStitchableType *)description;
@end

@implementation DtvStitchableArgument
- (instancetype)initWithName:(NSString *)name
			    type:(NSUInteger)type
			   index:(NSUInteger)index
		     description:(DtvStitchableType *)description
{
	self = [super init];
	if (self != nil) {
		_name = [name copy];
		_type = type;
		_index = index;
		_description = [description retain];
	}
	return self;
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
- (id)dataTypeDescription
{
	return _description;
}
- (void)dealloc
{
	[_name release];
	[_description release];
	[super dealloc];
}
@end

/* ------------------------------------------------------------------ */
/* MTLDataType / MTLArgumentType codes                                 */
/* ------------------------------------------------------------------ */

/* MTLDataType, from <Metal/MTLArgument.h>. */
#define DTV_MTL_DATA_TYPE_STRUCT 1
#define DTV_MTL_DATA_TYPE_FLOAT 3
#define DTV_MTL_DATA_TYPE_FLOAT2 4
#define DTV_MTL_DATA_TYPE_FLOAT3 5
#define DTV_MTL_DATA_TYPE_FLOAT4 6
#define DTV_MTL_DATA_TYPE_HALF 16
#define DTV_MTL_DATA_TYPE_HALF2 17
#define DTV_MTL_DATA_TYPE_HALF3 18
#define DTV_MTL_DATA_TYPE_HALF4 19

/* The two non-public MTLArgumentType codes Core Image counts for by-value data, as
 * Apple's own compiler assigns them to a [[stitchable]] function's arguments (see
 * tests/stitchable_ref.m): 0x12 for a scalar or vector passed by value, 0x1d for the
 * coreimage::destination struct. */
#define DTV_MTL_ARGUMENT_TYPE_BY_VALUE 0x12
#define DTV_MTL_ARGUMENT_TYPE_STRUCT 0x1d

/* ------------------------------------------------------------------ */
/* Type descriptor parsing                                             */
/* ------------------------------------------------------------------ */

/* Parse a type descriptor node (air.float_type, air.vector_type, air.struct_type) into
 * a DtvStitchableType. NULL when the node is not one of those. */
static DtvStitchableType *
dtv_parse_type_desc(void *node)
{
	unsigned n = 0;
	void **ops = dtv_md_operands(node, &n);
	char *tag;
	DtvStitchableType *result = nil;

	if (ops == NULL || n < 1) {
		free(ops);
		return nil;
	}
	tag = dtv_md_string(ops[0]);
	if (tag == NULL) {
		free(ops);
		return nil;
	}

	if (strcmp(tag, "air.float_type") == 0 && n >= 3) {
		/* !{!"air.float_type", i32 size, i32 align, null}: size 4 is
		 * float, 2 is half. */
		unsigned long long size = dtv_md_int(ops[1]);
		NSUInteger dt = size == 2 ? DTV_MTL_DATA_TYPE_HALF :
					  DTV_MTL_DATA_TYPE_FLOAT;

		result = [[DtvStitchableType alloc] initWithDataType:dt

							    typeName:nil

							     members:nil];
	} else if (strcmp(tag, "air.vector_type") == 0 && n >= 6) {
		/* !{!"air.vector_type", i32 size, i32 align, null, elem, i32 count} */
		void *elem = ops[4];
		unsigned long long count = dtv_md_int(ops[5]);
		unsigned en = 0;
		void **eops = dtv_md_operands(elem, &en);
		char *etag = eops != NULL && en >= 1 ? dtv_md_string(eops[0]) : NULL;
		NSUInteger dt = 0;

		if (etag != NULL && strcmp(etag, "air.float_type") == 0 && en >= 2) {
			unsigned long long esize = dtv_md_int(eops[1]);

			if (esize == 2) {
				/* halfN: Half=16, Half2=17, ... */
				dt = count >= 1 && count <= 4 ?
					     DTV_MTL_DATA_TYPE_HALF + (NSUInteger)count - 1 :
					     0;
			} else {
				/* floatN: Float=3, Float2=4, ... */
				dt = count >= 1 && count <= 4 ?
					     DTV_MTL_DATA_TYPE_FLOAT + (NSUInteger)count - 1 :
					     0;
			}
		}
		free(etag);
		free(eops);
		if (dt != 0) {
			result = [[DtvStitchableType alloc] initWithDataType:dt

								    typeName:nil

								     members:nil];
		}
	} else if (strcmp(tag, "air.struct_type") == 0 && n >= 6) {
		/* !{!"air.struct_type", i32 size, i32 align, null, !"name",
		 *     !{!field, ...}} */
		char *type_name = dtv_md_string(ops[4]);
		void *fields_node = ops[5];
		unsigned fn = 0;
		void **fops = dtv_md_operands(fields_node, &fn);
		NSMutableArray *members = [NSMutableArray array];

		for (unsigned i = 0; fops != NULL && i < fn; i++) {
			/* !{!"air.record_field", i32 offset, i32 size,
			 *     type_desc, !"name", null} */
			unsigned rn = 0;
			void **rops = dtv_md_operands(fops[i], &rn);
			char *rtag = rops != NULL && rn >= 1 ?
					 dtv_md_string(rops[0]) :
					 NULL;

			if (rtag != NULL &&
			    strcmp(rtag, "air.record_field") == 0 && rn >= 5) {
				unsigned long long offset = dtv_md_int(rops[1]);
				DtvStitchableType *ft =
				    dtv_parse_type_desc(rops[3]);
				char *fname = dtv_md_string(rops[4]);

				if (ft != nil && fname != NULL) {
					DtvStitchableMember *m =
					    [[DtvStitchableMember alloc]
						initWithName:[NSString
							     stringWithUTF8String:fname]
						     dataType:[ft dataType]
							    index:i
							   offset:(NSUInteger)offset];
					[members addObject:m];
					[m release];
				}
				[ft release];
				free(fname);
			}
			free(rtag);
			free(rops);
		}
		free(fops);
		result = [[DtvStitchableType alloc]
		    initWithDataType:DTV_MTL_DATA_TYPE_STRUCT
			    typeName:type_name != NULL ?
					     [NSString stringWithUTF8String:type_name] :
					     nil
			     members:members];
		free(type_name);
	}

	free(tag);
	free(ops);
	return result;
}

/* ------------------------------------------------------------------ */
/* The air.visible walk                                                */
/* ------------------------------------------------------------------ */

/* The stitching_info node of the air.visible entry whose function is named NAME, or
 * NULL. The returned node belongs to the module; the caller disposes the module. */
static void *
dtv_find_stitching(void *module, NSString *name)
{
	unsigned n = llvm.named_md_num_operands(module, "air.visible");
	void **entries;
	void *found = NULL;

	if (n == 0) {
		return NULL;
	}
	entries = calloc(n, sizeof(void *));
	if (entries == NULL) {
		return NULL;
	}
	llvm.named_md_operands(module, "air.visible", entries);
	for (unsigned i = 0; i < n && found == NULL; i++) {
		/* entry = !{function, output, inputs, stitching} */
		unsigned en = 0;
		void **eops = dtv_md_operands(entries[i], &en);
		const char *fname;

		if (eops == NULL || en < 4 || eops[0] == NULL) {
			free(eops);
			continue;
		}
		fname = llvm.value_name(eops[0]);
		if (fname != NULL &&
		    strcmp(fname, [name UTF8String]) == 0) {
			found = eops[3];
		}
		free(eops);
	}
	free(entries);
	return found;
}

/* Parse the module of BITCODE and call BODY with its stitching_info node for NAME.
 * Returns NO when the bitcode cannot be read or has no entry for NAME. */
static BOOL
dtv_with_stitching(NSData *bitcode, NSString *name,
		   BOOL (^body)(void *stitching))
{
	void *ctx, *buf, *module = NULL;
	void *stitching;
	BOOL ok = NO;

	if (!dtv_llvm_load() || bitcode == nil || [bitcode length] == 0) {
		return NO;
	}
	ctx = llvm.context_create();
	buf = llvm.memory_buffer_create([bitcode bytes], [bitcode length], "air", 0);
	if (ctx == NULL || buf == NULL) {
		return NO;
	}
	if (llvm.parse_bitcode(ctx, buf, &module) != 0 || module == NULL) {
		llvm.context_dispose(ctx);
		return NO;
	}
	stitching = dtv_find_stitching(module, name);
	if (stitching != NULL) {
		ok = body(stitching);
	}
	llvm.dispose_module(module);
	llvm.context_dispose(ctx);
	return ok;
}

/* The return type descriptor is the first operand of stitching_info after the tag;
 * each following operand is a stitching_argument !{tag, stitching_type, !"name"}. */
static DtvStitchableType *
dtv_return_type_from_stitching(void *stitching)
{
	unsigned n = 0;
	void **ops = dtv_md_operands(stitching, &n);
	DtvStitchableType *result = nil;

	if (ops == NULL || n < 2) {
		free(ops);
		return nil;
	}
	/* ops[1] = !{!"air.stitching_type", type_desc, load, store, destroy, copy} */
	{
		unsigned sn = 0;
		void **sops = dtv_md_operands(ops[1], &sn);

		if (sops != NULL && sn >= 2) {
			result = dtv_parse_type_desc(sops[1]);
		}
		free(sops);
	}
	free(ops);
	return result;
}

static NSArray *
dtv_arguments_from_stitching(void *stitching)
{
	unsigned n = 0;
	void **ops = dtv_md_operands(stitching, &n);
	NSMutableArray *arguments = [NSMutableArray array];

	if (ops == NULL || n < 2) {
		free(ops);
		return nil;
	}
	/* ops[0] is the "air.stitching_info" tag, ops[1] the return type; the
	 * arguments start at ops[2]. */
	for (unsigned i = 2; i < n; i++) {
		/* ops[i] = !{!"air.stitching_argument", stitching_type, !"name"} */
		unsigned an = 0;
		void **aops = dtv_md_operands(ops[i], &an);
		char *atag;

		if (aops == NULL || an < 3) {
			free(aops);
			continue;
		}
		atag = dtv_md_string(aops[0]);
		if (atag == NULL || strcmp(atag, "air.stitching_argument") != 0) {
			free(atag);
			free(aops);
			continue;
		}
		free(atag);
		{
			/* aops[1] = !{!"air.stitching_type", type_desc, ...} */
			unsigned tn = 0;
			void **tops = dtv_md_operands(aops[1], &tn);
			DtvStitchableType *type = nil;
			char *name;

			if (tops != NULL && tn >= 2) {
				type = dtv_parse_type_desc(tops[1]);
			}
			free(tops);
			name = dtv_md_string(aops[2]);
			if (type != nil && name != NULL) {
				NSUInteger arg_type =
				    [type dataType] == DTV_MTL_DATA_TYPE_STRUCT ?
					    DTV_MTL_ARGUMENT_TYPE_STRUCT :
					    DTV_MTL_ARGUMENT_TYPE_BY_VALUE;
				DtvStitchableArgument *arg =
				    [[DtvStitchableArgument alloc]
					initWithName:[NSString
						     stringWithUTF8String:name]
						     type:arg_type
						    index:0
					      description:type];
				[arguments addObject:arg];
				[arg release];
			}
			[type release];
			free(name);
		}
		free(aops);
	}
	free(ops);
	return arguments;
}

/* ------------------------------------------------------------------ */
/* Public entry points                                                 */
/* ------------------------------------------------------------------ */

id
dtv_stitchable_return_type(NSData *bitcode, NSString *name)
{
	__block DtvStitchableType *result = nil;

	dtv_with_stitching(bitcode, name, ^BOOL(void *stitching) {
		result = dtv_return_type_from_stitching(stitching);
		return result != nil;
	});
	return [result autorelease];
}

NSArray *
dtv_stitchable_arguments(NSData *bitcode, NSString *name)
{
	__block NSArray *result = nil;

	dtv_with_stitching(bitcode, name, ^BOOL(void *stitching) {
		result = [dtv_arguments_from_stitching(stitching) retain];
		return result != nil;
	});
	return [result autorelease];
}
