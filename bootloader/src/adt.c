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

const uint8_t *adt_prop_const(const uint8_t *adt, const char *path, const char *name, int *len)
{
	int length = 0;
	const uint8_t *value = find(adt, path, name, &length);

	if (value != 0 && len != 0) {
		*len = length;
	}
	return value;
}

uint8_t *adt_prop(uint8_t *adt, const char *path, const char *name, int *len)
{
	return (uint8_t *)adt_prop_const(adt, path, name, len);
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

/* Length of text. */
static int text_length(const char *text)
{
	int length = 0;

	while (text[length] != '\0') {
		length++;
	}
	return length;
}

/*
 * Gives a node another name, in place: the value of its "name" property,
 * the NUL included, must be as long as the new name, for the tree keeps the
 * length of every property and nothing moves. The node is looked up by the
 * name it has, so adt_put_name(adt, "/PRAM", "pram") is done once. Returns 1
 * when the name was written, 0 when nothing was: no such node, a name that
 * is not a C string, or one of another length.
 */
int adt_put_name(uint8_t *adt, const char *path, const char *name)
{
	uint8_t *stored;
	unsigned int i;
	int len = 0;
	int wanted;

	stored = adt_prop(adt, path, "name", &len);
	if (stored == 0 || len < 1 || stored[len - 1] != '\0') {
		return 0;
	}
	wanted = text_length(name);
	if (wanted + 1 != len || wanted == 0) {
		return 0;
	}
	for (i = 0; i < (unsigned int)len; i++) {
		stored[i] = (uint8_t)name[i];
	}
	return 1;
}

/*
 * The three characters of the revision at the end of model, or 0. model is
 * the "model" string of the firmware's tree and len its length there, the
 * NUL included and not trusted to be there: the revision is read only when
 * the string ends with " Rev D.D" (D one digit 0-9, nothing after it but the
 * NUL at model[len - 1]), as "Raspberry Pi 5 Model B Rev 1.1" does. Any
 * other shape -- another board's model, a revision of more than three
 * characters, a missing NUL -- has no revision here.
 */
static const char *model_revision(const char *model, int len)
{
	if (model == 0 || len < 9 || model[len - 1] != '\0' || model[len - 2] < '0' ||
	    model[len - 2] > '9' || model[len - 3] != '.' || model[len - 4] < '0' ||
	    model[len - 4] > '9' || model[len - 5] != ' ' || model[len - 6] != 'v' ||
	    model[len - 7] != 'e' || model[len - 8] != 'R' || model[len - 9] != ' ') {
		return 0;
	}
	return model + len - 4;
}

/*
 * The offset, in the C string at p (len bytes), of the three characters after
 * "Rev " when they are exactly three and are followed by ")"; -1 when the
 * string has no such place. The string must hold its NUL within its len
 * bytes, and the place is looked for in the text before it, so the three
 * bytes the caller writes at the offset stay inside the property.
 */
static int rev_place(const uint8_t *p, int len)
{
	int text = 0;
	int i;

	while (text < len && p[text] != 0) {
		text++;
	}
	if (text == len) {
		return -1;
	}
	for (i = 0; i + 8 <= text; i++) {
		if (p[i] == 'R' && p[i + 1] == 'e' && p[i + 2] == 'v' && p[i + 3] == ' ' &&
		    p[i + 7] == ')') {
			return i + 4;
		}
	}
	return -1;
}

/*
 * The revision of the board in /product, which only the running board knows:
 * the firmware's tree names it at the end of /model, and the payload's tree
 * keeps a placeholder of the same length in the product-name and
 * product-description of /product ("Rev 1.x", for a "Rev 1.1"). Both places
 * are found before either is written, so the two properties change together
 * or not at all. Returns 1 when both were written, 0 when nothing was.
 */
int adt_product_revision(uint8_t *adt, const char *model, int len)
{
	const char *revision = model_revision(model, len);
	uint8_t *name;
	uint8_t *description;
	int name_len = 0;
	int description_len = 0;
	int name_at;
	int description_at;
	int i;

	if (revision == 0) {
		return 0;
	}
	name = adt_prop(adt, "/product", "product-name", &name_len);
	description = adt_prop(adt, "/product", "product-description", &description_len);
	if (name == 0 || description == 0) {
		return 0;
	}
	name_at = rev_place(name, name_len);
	description_at = rev_place(description, description_len);
	if (name_at < 0 || description_at < 0) {
		return 0;
	}
	for (i = 0; i < 3; i++) {
		name[name_at + i] = (uint8_t)revision[i];
		description[description_at + i] = (uint8_t)revision[i];
	}
	return 1;
}
