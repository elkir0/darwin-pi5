#ifndef DARWINTV_ADT_H
#define DARWINTV_ADT_H

#include <stdint.h>

/*
 * Walker for the Apple device tree the payload carries (tools/adt/adt.py):
 *   node  { u32 nprops, u32 nchildren, prop props[nprops], node children [...] }
 *   prop  { char name[32], u32 length, u8 value[length], padding to 4 bytes }
 * Each node's first property is "name".
 */

/* Value of a property, or 0. path is "/chosen" or "/cpus/cpu0". */
uint8_t *adt_prop(uint8_t *adt, const char *path, const char *name, int *len);
/* The same, of a tree that is only read. */
const uint8_t *adt_prop_const(const uint8_t *adt, const char *path, const char *name, int *len);
/* Whether a property of at least min_len bytes is there; the tree is only read. */
int adt_has_prop(const uint8_t *adt, const char *path, const char *name, int min_len);
/* Writes a little-endian u64 property in place; returns 1 on success. */
int adt_put_u64(uint8_t *adt, const char *path, const char *name, uint64_t value);
/* Writes a little-endian u32 property in place; returns 1 on success. */
int adt_put_u32(uint8_t *adt, const char *path, const char *name, uint32_t value);
/*
 * Gives a node another name, in place: the value of its "name" property, the
 * NUL included, must be as long as the new name, for the tree keeps the
 * length of every property and nothing moves. The node is looked up by the
 * name it has, so a node is renamed once. Returns 1 when the name was
 * written, 0 when nothing was: no such node, or a name of another length.
 */
int adt_put_name(uint8_t *adt, const char *path, const char *name);
/*
 * Writes a little-endian u64 as the index-th 64-bit word of a property, in
 * place: a property of several u64, as /chosen/reserved-ranges is. Returns 1
 * on success.
 */
int adt_put_u64_at(uint8_t *adt, const char *path, const char *name, unsigned int index,
		   uint64_t value);
/*
 * The revision of the board in /product, which only the firmware's tree
 * knows. model is the "model" string of that tree and len its length there,
 * the NUL included and not trusted. When model ends with " Rev D.D" (D one
 * digit 0-9, nothing after it but the NUL) and the text of /product's
 * product-name and product-description each contain "Rev " followed by
 * exactly three characters and ")", those three characters become the
 * revision's, in place, in both properties. Returns 1 when both were
 * written, 0 when nothing was: no such node or property, a model of another
 * shape, a property that is not a C string. Never writes outside a property,
 * never one of the two alone.
 */
int adt_product_revision(uint8_t *adt, const char *model, int len);

#endif /* DARWINTV_ADT_H */
