#include "adt.h"

#include <stdint.h>

#define ADT_NAME_MAX 32

static uint32_t get32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static int name_equal(const uint8_t *stored, const char *name)
{
	unsigned int i;

	for (i = 0; i < ADT_NAME_MAX; i++) {
		if ((char)stored[i] != name[i]) {
			return 0;
		}
		if (name[i] == '\0') {
			return 1;
		}
	}
	return name[ADT_NAME_MAX] == '\0';
}

/* Start of the properties, then of the children, of the node at offset. */
static uint32_t node_body(const uint8_t *adt, uint32_t node, uint32_t *children)
{
	uint32_t nprops = get32(adt + node);
	uint32_t offset = node + 8u;
	uint32_t i;

	for (i = 0; i < nprops; i++) {
		offset += ADT_NAME_MAX + 4u;
		offset += ((get32(adt + offset - 4u) & 0x7fffffffu) + 3u) & ~3u;
	}
	*children = offset;
	return node + 8u;
}

/* Offset just past the node and all of its children. */
static uint32_t subtree_end(const uint8_t *adt, uint32_t node)
{
	uint32_t children;
	uint32_t count = get32(adt + node + 4u);
	uint32_t i;

	(void)node_body(adt, node, &children);
	for (i = 0; i < count; i++) {
		children = subtree_end(adt, children);
	}
	return children;
}

static uint32_t child_node(const uint8_t *adt, uint32_t parent, const char *name)
{
	uint32_t children;
	uint32_t count = get32(adt + parent + 4u);
	uint32_t node;
	uint32_t i;

	(void)node_body(adt, parent, &children);
	node = children;
	for (i = 0; i < count; i++) {
		/* A node's first property is "name" and its value is the node's name. */
		if (name_equal(adt + node + 8u, "name") != 0 &&
		    name_equal(adt + node + 8u + ADT_NAME_MAX + 4u, name) != 0) {
			return node;
		}
		node = subtree_end(adt, node);
	}
	return 0;
}

static const uint8_t *find(const uint8_t *adt, const char *path, const char *name, int *len)
{
	const char *component = path;
	uint32_t props;
	uint32_t nprops;
	uint32_t children;
	uint32_t node = 0;
	uint32_t i;

	while (*component == '/') {
		const char *start;
		char piece[ADT_NAME_MAX];
		unsigned int n = 0;

		component++;
		start = component;
		while (*component != '\0' && *component != '/') {
			component++;
		}
		if (component == start) {
			break;
		}
		if ((unsigned int)(component - start) >= sizeof(piece)) {
			return 0;
		}
		while (start + n != component) {
			piece[n] = start[n];
			n++;
		}
		piece[n] = '\0';
		node = child_node(adt, node, piece);
		if (node == 0) {
			return 0;
		}
	}

	props = node_body(adt, node, &children);
	nprops = get32(adt + node);
	for (i = 0; i < nprops; i++) {
		uint32_t length = get32(adt + props + ADT_NAME_MAX) & 0x7fffffffu;

		if (name_equal(adt + props, name) != 0) {
			*len = (int)length;
			return (uint8_t *)(adt + props + ADT_NAME_MAX + 4u);
		}
		props += ADT_NAME_MAX + 4u + ((length + 3u) & ~3u);
	}
	return 0;
}

uint8_t *adt_prop(uint8_t *adt, const char *path, const char *name, int *len)
{
	int length = 0;
	const uint8_t *value = find(adt, path, name, &length);

	if (value != 0 && len != 0) {
		*len = length;
	}
	return (uint8_t *)value;
}

int adt_has_prop(const uint8_t *adt, const char *path, const char *name, int min_len)
{
	int length = 0;
	const uint8_t *value = find(adt, path, name, &length);

	return value != 0 && length >= min_len;
}

/* Writes value as width little-endian bytes at offset of a property. */
static int put_le(uint8_t *adt, const char *path, const char *name, uint64_t offset, uint64_t value,
		  unsigned int width)
{
	int len;
	const uint8_t *p = find(adt, path, name, &len);
	unsigned int i;

	if (p == 0 || offset > (uint64_t)len || (uint64_t)len - offset < (uint64_t)width) {
		return 0;
	}
	for (i = 0; i < width; i++) {
		((uint8_t *)p)[offset + i] = (uint8_t)(value >> (8 * i));
	}
	return 1;
}

int adt_put_u64(uint8_t *adt, const char *path, const char *name, uint64_t value)
{
	return put_le(adt, path, name, 0, value, 8u);
}

int adt_put_u64_at(uint8_t *adt, const char *path, const char *name, unsigned int index,
		   uint64_t value)
{
	return put_le(adt, path, name, 8u * (uint64_t)index, value, 8u);
}

int adt_put_u32(uint8_t *adt, const char *path, const char *name, uint32_t value)
{
	return put_le(adt, path, name, 0, value, 4u);
}
