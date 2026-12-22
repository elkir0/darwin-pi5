/* tools/gpu/metal/stitchable.h — the arguments and return type of a [[stitchable]]
 * function, read out of its AIR (LLVM bitcode).
 *
 * Core Image compiles a CIKL kernel to Metal source with a [[stitchable]] function and
 * then asks the function object for its reflection: -returnType, -arguments, and per
 * argument -name, -type, -index, -dataTypeDescription (with -dataType, and for structs
 * -typeName and -members). On a device whose -compiler is nil those answers stay nil,
 * because Apple's _MTLFunctionInternal only fills them through the compiler's
 * reflectionWithFunction:. This file reads the same answers out of the function's
 * bitcodeData instead: the AIR of a [[stitchable]] function carries an air.visible
 * metadata node whose air.stitching_info lists the return type and each argument with
 * its name and type descriptor (air.float_type, air.vector_type, air.struct_type with
 * air.record_field members).
 *
 * The bitcode is read with Apple's libLLVM.dylib (dlopen()ed once, under a lock) through
 * the LLVM-C API; nothing of LLVM is linked.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_STITCHABLE_H
#define DTV_STITCHABLE_H

#import <Foundation/Foundation.h>

/* The return type of the stitchable function NAME in BITCODE (its bitcodeData), as an
 * object answering -dataType (an MTLDataType) and, for a struct, -typeName and
 * -members. nil when the bitcode has no air.visible entry for NAME or cannot be read. */
id dtv_stitchable_return_type(NSData *bitcode, NSString *name);

/* The arguments of the same function, as an array of objects answering -name, -type
 * (an MTLArgumentType), -index and -dataTypeDescription (which answers -dataType and,
 * for a struct, -typeName and -members). nil on the same conditions. */
NSArray *dtv_stitchable_arguments(NSData *bitcode, NSString *name);

#endif /* DTV_STITCHABLE_H */
