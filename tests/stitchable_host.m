/* tests/stitchable_host.m — the host-side builder test program.
 *
 * Built by tests/test_stitchable.py together with tools/gpu/metal/stitchable.m. Takes a
 * captured .air file (a stitchable function's bitcodeData, written by stitchable_ref.m)
 * and a function name, runs dtv_stitchable_return_type() and dtv_stitchable_arguments()
 * over it, and prints the same fields stitchable_ref.m prints for the real function, so
 * the test can compare the two field by field.
 *
 * Usage: stitchable_host FILE.air FUNCNAME
 *
 * SPDX-License-Identifier: MIT
 */

#import <Foundation/Foundation.h>
#import <objc/message.h>

#import "stitchable.h"

static void dump_type(id type, NSString *prefix)
{
	NSUInteger dt;
	NSString *tn;
	NSArray *members;

	if (type == nil) {
		printf("%s=nil\n", prefix.UTF8String);
		return;
	}
	dt = ((NSUInteger (*)(id, SEL))objc_msgSend)(type, @selector(dataType));
	printf("%s.dataType=%lu\n", prefix.UTF8String, (unsigned long)dt);
	if (dt != 1) {
		return;
	}
	tn = ((NSString * (*)(id, SEL))objc_msgSend)(type, @selector(typeName));
	printf("%s.typeName=%s\n", prefix.UTF8String, tn ? tn.UTF8String : "(nil)");
	members = ((NSArray * (*)(id, SEL))objc_msgSend)(type, @selector(members));
	if (members == nil) {
		return;
	}
	printf("%s.memberCount=%lu\n", prefix.UTF8String,
	       (unsigned long)[members count]);
	for (NSUInteger i = 0; i < [members count]; i++) {
		id mem = [members objectAtIndexedSubscript:i];
		NSString *mn =
		    ((NSString * (*)(id, SEL))objc_msgSend)(mem, @selector(name));
		NSUInteger mdt = ((NSUInteger (*)(id, SEL))objc_msgSend)(
			mem, @selector(dataType));

		printf("%s.member[%lu].name=%s\n", prefix.UTF8String,
		       (unsigned long)i, mn ? mn.UTF8String : "(nil)");
		printf("%s.member[%lu].dataType=%lu\n", prefix.UTF8String,
		       (unsigned long)i, (unsigned long)mdt);
	}
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		NSData *bc;
		NSString *name;
		id retType;
		NSArray *args;
		NSUInteger nargs;

		if (argc < 3) {
			fprintf(stderr, "usage: %s FILE.air FUNCNAME\n", argv[0]);
			return 1;
		}
		bc = [NSData dataWithContentsOfFile:
			      [NSString stringWithUTF8String:argv[1]]];
		name = [NSString stringWithUTF8String:argv[2]];
		if (bc == nil) {
			fprintf(stderr, "cannot read %s\n", argv[1]);
			return 1;
		}

		printf("func.name=%s\n", name.UTF8String);
		printf("func.functionType=5\n");

		retType = dtv_stitchable_return_type(bc, name);
		dump_type(retType, @"func.returnType");

		args = dtv_stitchable_arguments(bc, name);
		nargs = args ? [args count] : 0;
		printf("func.argumentCount=%lu\n", (unsigned long)nargs);
		for (NSUInteger i = 0; i < nargs; i++) {
			id arg = [args objectAtIndexedSubscript:i];
			NSString *prefix = [NSString
				stringWithFormat:@"func.arg[%lu]", (unsigned long)i];
			NSString *aname = ((NSString * (*)(id, SEL))objc_msgSend)(
				arg, @selector(name));
			NSUInteger atype = ((NSUInteger (*)(id, SEL))objc_msgSend)(
				arg, @selector(type));
			NSUInteger aindex = ((NSUInteger (*)(id, SEL))objc_msgSend)(
				arg, @selector(index));
			id dtd;

			printf("%s.name=%s\n", prefix.UTF8String,
			       aname ? aname.UTF8String : "(nil)");
			printf("%s.type=%lu\n", prefix.UTF8String,
			       (unsigned long)atype);
			printf("%s.index=%lu\n", prefix.UTF8String,
			       (unsigned long)aindex);
			dtd = ((id (*)(id, SEL))objc_msgSend)(
				arg, @selector(dataTypeDescription));
			if (dtd != nil) {
				NSUInteger dtval =
					((NSUInteger (*)(id, SEL))objc_msgSend)(
						dtd, @selector(dataType));

				printf("%s.dataTypeDescription.dataType=%lu\n",
				       prefix.UTF8String, (unsigned long)dtval);
				if (dtval == 1) {
					dump_type(dtd, [prefix
						       stringByAppendingString:
						       @".dataTypeDescription"]);
				}
			}
		}
		printf("func.bitcodeLength=%lu\n", (unsigned long)[bc length]);
	}
	return 0;
}
