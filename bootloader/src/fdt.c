#include "fdt.h"

#include "board.h"
#include "pl011.h"

#include <stdint.h>

#define FDT_MAGIC 0xd00dfeedu
#define FDT_BEGIN_NODE 0x1u
#define FDT_END_NODE 0x2u
#define FDT_PROP 0x3u
#define FDT_NOP 0x4u
#define FDT_END 0x9u

#define FDT_HEADER_SIZE 40u
#define FDT_NAME_MAX 256
/* Nesting the reader follows when it looks for the parent of a node. */
#define FDT_MAX_DEPTH 32
/* Cells of a reg property when neither the node nor an ancestor declares
 * them (Devicetree specification). */
#define FDT_ADDRESS_CELLS 2u
#define FDT_SIZE_CELLS 1u
/* #interrupt-cells of a GIC, the default when the interrupt parent of the
 * console does not declare it: the value of the firmware tree of the Pi 5. */
#define FDT_INTERRUPT_CELLS 3u
/* The most cells of one interrupt the reader prints. */
#define FDT_MAX_CELLS 8u
/* Cursor value of an exhausted children walk. */
#define FDT_DONE UINT32_MAX

static int fits(const struct fdt *fdt, uint32_t offset, uint32_t length)
{
	return offset <= fdt->size && length <= fdt->size - offset;
}

/* The blob at offset, which fits() has checked. */
static const uint8_t *at(const struct fdt *fdt, uint32_t offset)
{
	return (const uint8_t *)(fdt->base + offset);
}

/* Big-endian cells at offset, at most two (64 bits). */
static uint32_t get32(const struct fdt *fdt, uint32_t offset)
{
	const uint8_t *p = at(fdt, offset);

	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
	       (uint32_t)p[3];
}

static uint32_t prop_offset(const struct fdt *fdt, const struct fdt_prop *prop)
{
	return (uint32_t)((uintptr_t)prop->data - fdt->base);
}

/* Big-endian cells at offset, at most two (64 bits). */
static uint64_t read_cells(const struct fdt *fdt, uint32_t offset, uint32_t cells)
{
	uint64_t value = 0;
	uint32_t i;

	for (i = 0; i < cells; i++) {
		value = (value << 32) | get32(fdt, offset + 4u * i);
	}
	return value;
}

static int string_equal(const char *a, const char *b)
{
	while (*a != '\0' && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

/* Offset of the token that follows the node name, or 0 if malformed. */
static uint32_t node_body(const struct fdt *fdt, uint32_t node)
{
	uint32_t off = node + 4u;

	while (off < fdt->size && at(fdt, off)[0] != 0) {
		off++;
	}
	if (off >= fdt->size) {
		return 0;
	}
	return (off + 4u) & ~3u; /* past the NUL, aligned to 4 bytes */
}

/* Offset of the token that follows the NOP/PROP token at off, or 0. */
static uint32_t skip_token(const struct fdt *fdt, uint32_t off)
{
	uint32_t len;

	if (!fits(fdt, off, 4)) {
		return 0;
	}
	off += 4u;
	switch (get32(fdt, off - 4u)) {
	case FDT_NOP:
		return off;
	case FDT_PROP:
		if (!fits(fdt, off, 8)) {
			return 0;
		}
		len = get32(fdt, off);
		off += 8u;
		if (!fits(fdt, off, len)) {
			return 0;
		}
		return off + ((len + 3u) & ~3u);
	default:
		return 0;
	}
}

int fdt_open(struct fdt *fdt, const void *blob, uint32_t max_size)
{
	fdt->base = (uintptr_t)blob;
	fdt->size = 0;
	if (max_size < FDT_HEADER_SIZE || get32(fdt, 0) != FDT_MAGIC) {
		return 0;
	}
	fdt->size = get32(fdt, 4);
	fdt->off_struct = get32(fdt, 8);
	fdt->off_strings = get32(fdt, 12);
	if (fdt->size < FDT_HEADER_SIZE || fdt->size > max_size || fdt->off_struct > fdt->size ||
	    fdt->off_strings > fdt->size) {
		return 0;
	}
	return 1;
}

int fdt_root(const struct fdt *fdt)
{
	if (!fits(fdt, fdt->off_struct, 4) || get32(fdt, fdt->off_struct) != FDT_BEGIN_NODE) {
		return -1;
	}
	return (int)fdt->off_struct;
}

const char *fdt_name(const struct fdt *fdt, int node)
{
	uint32_t off = (uint32_t)node + 4u;
	uint32_t end = off;

	if (node < 0) {
		return "";
	}
	while (end < fdt->size && at(fdt, end)[0] != 0 && end - off < FDT_NAME_MAX) {
		end++;
	}
	if (end >= fdt->size || end - off >= FDT_NAME_MAX) {
		return "";
	}
	return (const char *)at(fdt, off);
}

int fdt_children(const struct fdt *fdt, int parent, uint32_t *cursor)
{
	uint32_t off;
	uint32_t depth;
	uint32_t child;
	uint32_t token;

	if (*cursor == FDT_DONE) {
		return -1;
	}
	off = *cursor != 0 ? *cursor : node_body(fdt, (uint32_t)parent);
	while (off != 0 && fits(fdt, off, 4)) {
		token = get32(fdt, off);
		if (token == FDT_BEGIN_NODE) {
			child = off;
			off = node_body(fdt, off);
			/* Skip the subtree, then hand the child out. */
			depth = 0;
			while (off != 0 && fits(fdt, off, 4)) {
				token = get32(fdt, off);
				if (token == FDT_BEGIN_NODE) {
					depth++;
					off = node_body(fdt, off);
				} else if (token == FDT_END_NODE) {
					off += 4u;
					if (depth == 0) {
						break;
					}
					depth--;
				} else if (token == FDT_END) {
					off = 0;
				} else {
					off = skip_token(fdt, off);
				}
			}
			*cursor = off != 0 ? off : FDT_DONE;
			return (int)child;
		}
		if (token == FDT_END_NODE || token == FDT_END) {
			break;
		}
		off = skip_token(fdt, off);
	}
	*cursor = FDT_DONE;
	return -1;
}

/*
 * Parent of a node: -1 for the root, and for a node the walk does not reach.
 * The structure block is read once from the root, with the open nodes on a
 * stack, so the answer comes from the nesting alone and a malformed tree
 * cannot loop.
 */
static int parent_of(const struct fdt *fdt, int node)
{
	uint32_t stack[FDT_MAX_DEPTH];
	uint32_t depth = 0;
	uint32_t off = fdt->off_struct;
	uint32_t token;

	while (off != 0 && fits(fdt, off, 4)) {
		token = get32(fdt, off);
		if (token == FDT_END) {
			break;
		}
		if (token == FDT_BEGIN_NODE) {
			if ((int)off == node) {
				return depth != 0 ? (int)stack[depth - 1u] : -1;
			}
			if (depth >= FDT_MAX_DEPTH) {
				return -1;
			}
			stack[depth++] = off;
			off = node_body(fdt, off);
		} else if (token == FDT_END_NODE) {
			if (depth == 0) {
				break;
			}
			depth--;
			off += 4u;
		} else {
			off = skip_token(fdt, off);
		}
	}
	return -1;
}

int fdt_child(const struct fdt *fdt, int parent, const char *name)
{
	uint32_t cursor = 0;
	int node;

	while ((node = fdt_children(fdt, parent, &cursor)) >= 0) {
		if (string_equal(fdt_name(fdt, node), name)) {
			return node;
		}
	}
	return -1;
}

int fdt_path(const struct fdt *fdt, const char *path)
{
	char name[FDT_NAME_MAX];
	int node = fdt_root(fdt);

	while (node >= 0 && *path != '\0') {
		unsigned int i = 0;

		if (*path != '/') {
			return -1;
		}
		path++;
		while (path[i] != '\0' && path[i] != '/' && i < sizeof(name) - 1u) {
			name[i] = path[i];
			i++;
		}
		if (path[i] != '\0' && path[i] != '/') {
			return -1;
		}
		name[i] = '\0';
		if (i == 0) {
			break; /* trailing slash */
		}
		node = fdt_child(fdt, node, name);
		path += i;
	}
	return node;
}

/* NUL-terminated string in the strings block, or 0. */
static const char *string_at(const struct fdt *fdt, uint32_t offset)
{
	const uint8_t *end = at(fdt, fdt->size);
	const uint8_t *p = at(fdt, fdt->off_strings + offset);

	if (offset > fdt->size || fdt->off_strings + offset > fdt->size) {
		return 0;
	}
	while (p < end && *p != 0) {
		p++;
	}
	return p < end ? (const char *)at(fdt, fdt->off_strings + offset) : 0;
}

int fdt_prop(const struct fdt *fdt, int node, const char *name, struct fdt_prop *prop)
{
	uint32_t off;
	uint32_t depth = 0;
	uint32_t token;

	if (node < 0) {
		return 0;
	}
	off = node_body(fdt, (uint32_t)node);
	while (off != 0 && fits(fdt, off, 4)) {
		token = get32(fdt, off);
		if (token == FDT_END) {
			return 0;
		}
		if (token == FDT_END_NODE) {
			if (depth == 0) {
				return 0;
			}
			depth--;
		} else if (token == FDT_BEGIN_NODE) {
			depth++;
		} else if (token == FDT_PROP && depth == 0) {
			const char *pname;
			uint32_t len;

			if (!fits(fdt, off + 4u, 8u)) {
				return 0;
			}
			len = get32(fdt, off + 4u);
			pname = string_at(fdt, get32(fdt, off + 8u));
			if (pname == 0 || !fits(fdt, off + 12u, len)) {
				return 0;
			}
			if (string_equal(pname, name)) {
				prop->data = at(fdt, off + 12u);
				prop->len = (int)len;
				return 1;
			}
		}
		off = skip_token(fdt, off);
	}
	return 0;
}

/*
 * The root's "model" property, as the firmware's tree carries it ("Raspberry
 * Pi 5 Model B Rev 1.1", the NUL included in the length): the pointer, and
 * the length in *len. 0 when the tree has no root or no such property; fdt
 * may be 0. The loader reads the revision of the board at the end of it
 * (adt_product_revision).
 */
const uint8_t *fdt_model(const struct fdt *fdt, int *len)
{
	struct fdt_prop prop;
	int root;

	if (fdt == 0) {
		return 0;
	}
	root = fdt_root(fdt);
	if (root < 0 || fdt_prop(fdt, root, "model", &prop) == 0) {
		return 0;
	}
	*len = prop.len;
	return prop.data;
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

/* Whether a property is the one string text, NUL included. */
static int prop_is_string(const struct fdt_prop *prop, const char *text)
{
	return prop->len == text_length(text) + 1 &&
	       string_equal((const char *)prop->data, text) != 0;
}

/* Whether one of the NUL-separated strings of a property is text. */
static int prop_has_string(const struct fdt_prop *prop, const char *text)
{
	int i = 0;

	while (i < prop->len) {
		int j = 0;

		while (i + j < prop->len && prop->data[i + j] == (uint8_t)text[j] &&
		       text[j] != '\0') {
			j++;
		}
		if (i + j < prop->len && prop->data[i + j] == 0 && text[j] == '\0') {
			return 1;
		}
		while (i < prop->len && prop->data[i] != 0) {
			i++;
		}
		i++;
	}
	return 0;
}

/*
 * The node, from node up to the root, that declares a property, with the
 * property in *prop; -1 if none does.
 */
static int inherited_prop(const struct fdt *fdt, int node, const char *name, struct fdt_prop *prop)
{
	int owner;

	for (owner = node; owner >= 0; owner = parent_of(fdt, owner)) {
		if (fdt_prop(fdt, owner, name, prop) != 0) {
			return owner;
		}
	}
	return -1;
}

/*
 * Every node of the tree in document order, the root first: *cursor = 0
 * starts, then each call returns a node or -1.
 */
static int next_node(const struct fdt *fdt, uint32_t *cursor)
{
	uint32_t off = *cursor != 0 ? *cursor : fdt->off_struct;
	uint32_t token;

	while (off != 0 && fits(fdt, off, 4)) {
		token = get32(fdt, off);
		if (token == FDT_BEGIN_NODE) {
			uint32_t node = off;

			off = node_body(fdt, off);
			*cursor = off != 0 ? off : FDT_DONE;
			return (int)node;
		}
		if (token == FDT_END) {
			break;
		}
		off = token == FDT_END_NODE ? off + 4u : skip_token(fdt, off);
	}
	*cursor = FDT_DONE;
	return -1;
}

/*
 * The first node of the tree, in document order, whose "compatible" strings
 * hold text; -1 if there is none.
 */
static int find_compatible(const struct fdt *fdt, const char *text)
{
	struct fdt_prop prop;
	uint32_t cursor = 0;
	int node;

	while ((node = next_node(fdt, &cursor)) >= 0) {
		if (fdt_prop(fdt, node, "compatible", &prop) != 0 && prop_has_string(&prop, text)) {
			return node;
		}
	}
	return -1;
}

/* The node whose "phandle" is the value; -1 if there is none. */
static int find_phandle(const struct fdt *fdt, uint32_t phandle)
{
	struct fdt_prop prop;
	uint32_t cursor = 0;
	int node;

	while (phandle != 0 && (node = next_node(fdt, &cursor)) >= 0) {
		if (fdt_prop(fdt, node, "phandle", &prop) != 0 && prop.len == 4 &&
		    get32(fdt, prop_offset(fdt, &prop)) == phandle) {
			return node;
		}
	}
	return -1;
}

/*
 * Effective #address-cells or #size-cells of a node, for the reg of its
 * children: the node's own property, else the nearest ancestor's, else dflt.
 * The two properties are inherited (Devicetree specification), so a node
 * that does not declare them is read like its parent. One function answers
 * for the report and for the limit of usable RAM: they cannot disagree.
 */
uint32_t fdt_cells(const struct fdt *fdt, int node, const char *name, uint32_t dflt)
{
	struct fdt_prop prop;

	if (inherited_prop(fdt, node, name, &prop) >= 0 && prop.len == 4) {
		return get32(fdt, prop_offset(fdt, &prop));
	}
	return dflt;
}

/*
 * The address of a node: the address cells of its reg property, read with the
 * cells of its parent. A parent may declare no size cell at all, as /cpus
 * does; 0 is returned when there is no such address.
 */
static int node_address(const struct fdt *fdt, int node, uint64_t *address)
{
	struct fdt_prop prop;
	int parent = parent_of(fdt, node);
	uint32_t address_cells;
	uint32_t size_cells;

	if (parent < 0) {
		return 0;
	}
	address_cells = fdt_cells(fdt, parent, "#address-cells", FDT_ADDRESS_CELLS);
	size_cells = fdt_cells(fdt, parent, "#size-cells", FDT_SIZE_CELLS);
	if (fdt_prop(fdt, node, "reg", &prop) == 0 || address_cells < 1u || address_cells > 2u ||
	    size_cells > 2u || (uint32_t)prop.len < 4u * (address_cells + size_cells)) {
		return 0;
	}
	*address = read_cells(fdt, prop_offset(fdt, &prop), address_cells);
	return 1;
}

int fdt_regions(const struct fdt *fdt, int node, const char *name, struct fdt_region *out, int max,
		uint32_t address_cells, uint32_t size_cells)
{
	struct fdt_prop prop;
	uint32_t base;
	uint32_t stride;
	uint32_t off;
	int count = 0;

	if (fdt_prop(fdt, node, name, &prop) == 0 || address_cells < 1u || address_cells > 2u ||
	    size_cells < 1u || size_cells > 2u) {
		return 0;
	}
	base = prop_offset(fdt, &prop);
	stride = 4u * (address_cells + size_cells);
	for (off = 0; off + stride <= (uint32_t)prop.len && count < max; off += stride) {
		uint64_t address = read_cells(fdt, base + off, address_cells);
		uint64_t size = read_cells(fdt, base + off + 4u * address_cells, size_cells);

		out[count].start = address;
		out[count].size = size;
		count++;
	}
	return count;
}

static void report_decimal(uint32_t value);

/* Whether /chosen/linux,initrd-start or -end is one cell or two. */
static int initrd_prop_len(int len)
{
	return len == 4 || len == 8;
}

void fdt_initrd_report(const struct fdt *fdt)
{
	static const char *const names[2] = {"linux,initrd-start", "linux,initrd-end"};
	struct fdt_prop prop;
	int node = fdt_path(fdt, "/chosen");
	int i;

	pl011_puts(PL011_BASE, "fdt:     initrd");
	for (i = 0; i < 2; i++) {
		pl011_puts(PL011_BASE, i == 0 ? " start " : ", end ");
		if (node >= 0 && fdt_prop(fdt, node, names[i], &prop) != 0) {
			report_decimal((uint32_t)prop.len);
			pl011_puts(PL011_BASE, " bytes");
		} else {
			pl011_puts(PL011_BASE, "absent");
		}
	}
	pl011_puts(PL011_BASE, "\n");
}

int fdt_initrd(const struct fdt *fdt, struct fdt_region *out)
{
	struct fdt_prop start;
	struct fdt_prop end;
	uint64_t first;
	uint64_t last;
	int node = fdt_path(fdt, "/chosen");

	if (node < 0) {
		return 0;
	}
	/* A cell or two in each property, as Linux reads them
	 * (early_init_dt_check_for_initrd): the length of the property says how
	 * many, not the #address-cells of the root. */
	if (fdt_prop(fdt, node, "linux,initrd-start", &start) == 0 ||
	    fdt_prop(fdt, node, "linux,initrd-end", &end) == 0 || !initrd_prop_len(start.len) ||
	    !initrd_prop_len(end.len)) {
		return 0;
	}
	first = read_cells(fdt, prop_offset(fdt, &start), (uint32_t)start.len / 4u);
	last = read_cells(fdt, prop_offset(fdt, &end), (uint32_t)end.len / 4u);
	out->start = first;
	out->size = last - first;
	/* The region is as long as what the firmware loaded, a root of gigabytes
	 * included: the size of the tree does not bound it. An end at or below the
	 * start is not a region. */
	return last > first;
}

int fdt_initrd_root(const struct fdt_region *initrd, uint64_t payload_size, struct fdt_region *out)
{
	uint64_t base;

	/* A size near 2^64 would wrap when rounded up; it does not fit a region
	 * the tree can name either. */
	if (payload_size == 0 || payload_size > UINT64_MAX - FDT_ROOT_ALIGN ||
	    payload_size > initrd->size) {
		return 0;
	}
	base = (payload_size + FDT_ROOT_ALIGN - 1u) & ~(uint64_t)(FDT_ROOT_ALIGN - 1u);
	/* The payload ends where the region does, or the boundary falls past its
	 * end: there is nothing behind it. Below that, start + base is less than
	 * the end of the region, which the tree gives. */
	if (base >= initrd->size) {
		return 0;
	}
	out->start = initrd->start + base;
	out->size = initrd->size - base;
	return 1;
}

int fdt_reserved(const struct fdt *fdt, struct fdt_region *out, int max)
{
	uint32_t off = get32(fdt, 16);
	int count = 0;

	while (fits(fdt, off, 16) && count < max) {
		uint64_t address = ((uint64_t)get32(fdt, off) << 32) | get32(fdt, off + 4u);
		uint64_t size = ((uint64_t)get32(fdt, off + 8u) << 32) | get32(fdt, off + 12u);

		if (address == 0 && size == 0) {
			break;
		}
		out[count].start = address;
		out[count].size = size;
		count++;
		off += 16u;
	}
	return count;
}

/* The root children whose device_type is "memory", one at a time: *cursor = 0
 * starts, then each call returns a node or -1. */
static int next_memory_node(const struct fdt *fdt, int root, uint32_t *cursor)
{
	struct fdt_prop prop;
	int node;

	while ((node = fdt_children(fdt, root, cursor)) >= 0) {
		if (fdt_prop(fdt, node, "device_type", &prop) != 0 && prop.len == 7 &&
		    string_equal((const char *)prop.data, "memory") != 0) {
			return node;
		}
	}
	return -1;
}

/* Banks of every memory node, each read with the cells its node inherits. */
int fdt_memory_banks(const struct fdt *fdt, struct fdt_region *out, int max)
{
	uint32_t cursor = 0;
	int total = 0;
	int root = fdt_root(fdt);
	int node;

	if (root < 0) {
		return 0;
	}
	while (total < max && (node = next_memory_node(fdt, root, &cursor)) >= 0) {
		total += fdt_regions(fdt, node, "reg", out + total, max - total,
				     fdt_cells(fdt, node, "#address-cells", FDT_ADDRESS_CELLS),
				     fdt_cells(fdt, node, "#size-cells", FDT_SIZE_CELLS));
	}
	return total;
}

/* Regions of the /reserved-memory children that have a reg property, each read
 * with the cells /reserved-memory inherits. */
int fdt_reserved_regions(const struct fdt *fdt, struct fdt_region *out, int max)
{
	uint32_t cursor = 0;
	int total = 0;
	int node = fdt_path(fdt, "/reserved-memory");
	int child;

	if (node < 0) {
		return 0;
	}
	while (total < max && (child = fdt_children(fdt, node, &cursor)) >= 0) {
		total += fdt_regions(fdt, child, "reg", out + total, max - total,
				     fdt_cells(fdt, node, "#address-cells", FDT_ADDRESS_CELLS),
				     fdt_cells(fdt, node, "#size-cells", FDT_SIZE_CELLS));
	}
	return total;
}

/* Both ends of a region: an absurd size ends at the top instead of wrapping. */
static void region_bounds(const struct fdt_region *region, uint64_t *start, uint64_t *end)
{
	*start = region->start;
	*end =
	    region->size > UINT64_MAX - region->start ? UINT64_MAX : region->start + region->size;
}

/*
 * End of the RAM XNU may use: the /memory bank that holds base, capped by
 * base + window, and cut at the start of the first region the firmware
 * reserved above base, among the /reserved-memory children and the memory
 * reservation block. Without a bank that holds base, the window is all we
 * know. The report prints the very regions this computes from.
 */
uint64_t fdt_ram_limit(const struct fdt *fdt, uint64_t base, uint64_t window)
{
	struct fdt_region regions[FDT_MAX_BANKS];
	uint64_t bank_end = 0;
	uint64_t limit;
	int count;
	int i;

	limit = window > UINT64_MAX - base ? UINT64_MAX : base + window;
	if (fdt == 0 || fdt_root(fdt) < 0) {
		return limit;
	}
	count = fdt_memory_banks(fdt, regions, FDT_MAX_BANKS);
	for (i = 0; i < count; i++) {
		uint64_t start;
		uint64_t end;

		region_bounds(&regions[i], &start, &end);
		if (start <= base && base < end && end > bank_end) {
			bank_end = end;
		}
	}
	if (bank_end != 0 && bank_end < limit) {
		limit = bank_end;
	}

	count = fdt_reserved_regions(fdt, regions, FDT_MAX_BANKS);
	for (i = 0; i < count; i++) {
		if (regions[i].start > base && regions[i].start < limit) {
			limit = regions[i].start;
		}
	}
	count = fdt_reserved(fdt, regions, FDT_MAX_BANKS);
	for (i = 0; i < count; i++) {
		if (regions[i].start > base && regions[i].start < limit) {
			limit = regions[i].start;
		}
	}
	return limit;
}

/* The part of [start, end) that lies in [base, limit), if there is one. */
static int clip_range(uint64_t start, uint64_t end, uint64_t base, uint64_t limit,
		      uint64_t *clipped, uint64_t *clipped_end)
{
	if (start < base) {
		start = base;
	}
	if (end > limit) {
		end = limit;
	}
	*clipped = start;
	*clipped_end = end;
	return start < end;
}

/* Rounds a range out to whole 16 KiB pages: an end that would wrap stays. */
static void round_range_out(struct fdt_region *range)
{
	uint64_t start = range->start & ~(uint64_t)(FDT_PAGE_16K - 1u);
	uint64_t end = range->start + range->size;

	if (end <= UINT64_MAX - (FDT_PAGE_16K - 1u)) {
		end = (end + FDT_PAGE_16K - 1u) & ~(uint64_t)(FDT_PAGE_16K - 1u);
	}
	range->start = start;
	range->size = end - start;
}

/*
 * Sorts the ranges by start and merges those that touch or overlap. They all
 * lie in one window, so no end wraps. Returns how many are left.
 */
static int merge_ranges(struct fdt_region *ranges, int count)
{
	int kept = 0;
	int i;
	int j;

	for (i = 1; i < count; i++) {
		struct fdt_region range = ranges[i];

		for (j = i - 1; j >= 0 && ranges[j].start > range.start; j--) {
			ranges[j + 1] = ranges[j];
		}
		ranges[j + 1] = range;
	}
	for (i = 0; i < count; i++) {
		if (kept != 0 &&
		    ranges[kept - 1].start + ranges[kept - 1].size >= ranges[i].start) {
			uint64_t end = ranges[i].start + ranges[i].size;

			if (end > ranges[kept - 1].start + ranges[kept - 1].size) {
				ranges[kept - 1].size = end - ranges[kept - 1].start;
			}
		} else {
			ranges[kept++] = ranges[i];
		}
	}
	return kept;
}

/*
 * The window of a kernel that withholds the RAM it must not use, and that
 * RAM (Q37; fdt.h has the contract). XNU manages one range without a hole:
 * the pages of the window that are no RAM, or that the firmware kept, are
 * given to it and never released to its free lists. Its first allocations
 * come up from image_end in one piece, so none of those pages may be among
 * them: that is the clearance. A tree that does not say everything, because
 * a list of regions is cut short, gets today's window.
 */
void fdt_withheld(const struct fdt *fdt, uint64_t base, uint64_t window, uint64_t image_end,
		  struct fdt_withheld *out)
{
	/* The banks as clipped, then the reserved regions, then the reservations. */
	struct fdt_region banks[FDT_MAX_BANKS];
	/* One gap more than the banks, then both lists of reserved regions. */
	struct fdt_region ranges[3 * FDT_MAX_BANKS + 1];
	uint64_t today;
	uint64_t limit;
	uint64_t top = 0;
	uint64_t end;
	uint64_t cursor;
	int count;
	int total = 0;
	int nbanks;
	int i;

	today = fdt_ram_limit(fdt, base, window);
	limit = window > UINT64_MAX - base ? UINT64_MAX : base + window;
	out->end = today;
	out->count = 0;
	out->status = FDT_WITHHELD_NONE;
	if (fdt == 0 || fdt_root(fdt) < 0) {
		return;
	}
	nbanks = fdt_memory_banks(fdt, banks, FDT_MAX_BANKS);
	if (nbanks == 0 || nbanks == FDT_MAX_BANKS) {
		return;
	}
	/* The top of the highest bank that rises above the base. */
	for (i = 0; i < nbanks; i++) {
		uint64_t start;
		uint64_t bank_end;

		region_bounds(&banks[i], &start, &bank_end);
		if (bank_end > base && bank_end > top) {
			top = bank_end;
		}
	}
	if (top == 0) {
		return;
	}
	end = top < limit ? top : limit;
	if (end <= today) {
		return; /* no bank above the window the kernel already gets */
	}

	/* The banks inside the window, one sorted list: what is between them is no RAM. */
	count = 0;
	for (i = 0; i < nbanks; i++) {
		uint64_t start;
		uint64_t bank_end;

		region_bounds(&banks[i], &start, &bank_end);
		if (clip_range(start, bank_end, base, end, &start, &bank_end) != 0) {
			banks[count].start = start;
			banks[count].size = bank_end - start;
			count++;
		}
	}
	count = merge_ranges(banks, count);
	cursor = base;
	for (i = 0; i <= count; i++) {
		uint64_t next = i < count ? banks[i].start : end;

		if (cursor < next) {
			ranges[total].start = cursor;
			ranges[total].size = next - cursor;
			total++;
		}
		if (i < count && banks[i].start + banks[i].size > cursor) {
			cursor = banks[i].start + banks[i].size;
		}
	}

	/* What the firmware reserved inside the window. */
	count = fdt_reserved_regions(fdt, banks, FDT_MAX_BANKS);
	if (count == FDT_MAX_BANKS) {
		return;
	}
	for (i = 0; i < count; i++) {
		uint64_t start;
		uint64_t reserved_end;

		region_bounds(&banks[i], &start, &reserved_end);
		if (clip_range(start, reserved_end, base, end, &start, &reserved_end) != 0) {
			ranges[total].start = start;
			ranges[total].size = reserved_end - start;
			total++;
		}
	}
	count = fdt_reserved(fdt, banks, FDT_MAX_BANKS);
	if (count == FDT_MAX_BANKS) {
		return;
	}
	for (i = 0; i < count; i++) {
		uint64_t start;
		uint64_t reserved_end;

		region_bounds(&banks[i], &start, &reserved_end);
		if (clip_range(start, reserved_end, base, end, &start, &reserved_end) != 0) {
			ranges[total].start = start;
			ranges[total].size = reserved_end - start;
			total++;
		}
	}
	for (i = 0; i < total; i++) {
		round_range_out(&ranges[i]);
	}
	total = merge_ranges(ranges, total);
	if (total > FDT_MAX_WITHHELD) {
		out->status = FDT_WITHHELD_TOO_MANY;
		return;
	}
	for (i = 0; i < total; i++) {
		if (ranges[i].start < image_end + FDT_WITHHELD_CLEARANCE) {
			out->ranges[0] = ranges[i];
			out->status = FDT_WITHHELD_NEAR_IMAGE;
			return;
		}
	}
	for (i = 0; i < total; i++) {
		out->ranges[i] = ranges[i];
	}
	out->end = end;
	out->count = total;
	out->status = FDT_WITHHELD_WIDENED;
}

/*
 * Copies a struct fdt_withheld field by field: the loader is freestanding,
 * and a copy of a struct is a memcpy it has not.
 */
void fdt_withheld_copy(struct fdt_withheld *to, const struct fdt_withheld *from)
{
	uint32_t i;

	to->end = from->end;
	to->count = from->count;
	to->status = from->status;
	for (i = 0; i < FDT_MAX_WITHHELD; i++) {
		to->ranges[i].start = from->ranges[i].start;
		to->ranges[i].size = from->ranges[i].size;
	}
}

/* Prints "label: 0xstart+0xsize" lines; the first one gets the label. */
static void report_regions(const char *label, const struct fdt_region *regions, int count)
{
	int i;

	for (i = 0; i < count; i++) {
		pl011_puts(PL011_BASE, i == 0 ? label : "         ");
		pl011_put_hex(PL011_BASE, (uintptr_t)regions[i].start);
		pl011_puts(PL011_BASE, "+");
		pl011_put_hex(PL011_BASE, (uintptr_t)regions[i].size);
		pl011_puts(PL011_BASE, "\n");
	}
}

static void report_string(const char *label, const struct fdt_prop *prop)
{
	char text[129];
	int i;

	for (i = 0; i < prop->len && i < (int)sizeof(text) - 1; i++) {
		text[i] = (char)prop->data[i];
	}
	text[i] = '\0';
	pl011_puts(PL011_BASE, label);
	pl011_puts(PL011_BASE, text);
	pl011_puts(PL011_BASE, "\n");
}

/* A 32-bit number in decimal. */
static void report_decimal(uint32_t value)
{
	char digits[10];
	int n = 0;

	do {
		digits[n++] = (char)('0' + value % 10u);
		value /= 10u;
	} while (value != 0);
	while (n > 0) {
		pl011_putc(PL011_BASE, digits[--n]);
	}
}

/* One range as "0xstart+0xsize", after the label the caller printed. */
static void report_range(const struct fdt_region *range)
{
	pl011_put_hex(PL011_BASE, (uintptr_t)range->start);
	pl011_puts(PL011_BASE, "+");
	pl011_put_hex(PL011_BASE, (uintptr_t)range->size);
}

void fdt_withheld_report(const struct fdt_withheld *withheld)
{
	uint64_t pages = 0;
	int i;

	if (withheld->status == FDT_WITHHELD_NEAR_IMAGE) {
		pl011_puts(PL011_BASE, "fdt:     withheld refused ");
		report_range(&withheld->ranges[0]);
		pl011_puts(PL011_BASE, ": within ");
		pl011_put_hex(PL011_BASE, FDT_WITHHELD_CLEARANCE);
		pl011_puts(PL011_BASE, " of the image\n");
		return;
	}
	if (withheld->status == FDT_WITHHELD_TOO_MANY) {
		pl011_puts(PL011_BASE, "fdt:     withheld refused: more than ");
		report_decimal(FDT_MAX_WITHHELD);
		pl011_puts(PL011_BASE, " ranges\n");
		return;
	}
	if (withheld->status != FDT_WITHHELD_WIDENED) {
		return;
	}
	for (i = 0; i < withheld->count; i++) {
		pl011_puts(PL011_BASE, "fdt:     withheld ");
		report_range(&withheld->ranges[i]);
		pl011_puts(PL011_BASE, "\n");
		pages += withheld->ranges[i].size / FDT_PAGE_16K;
	}
	pl011_puts(PL011_BASE, "fdt:     withheld ");
	report_decimal((uint32_t)withheld->count);
	pl011_puts(PL011_BASE, withheld->count == 1 ? " range, " : " ranges, ");
	report_decimal((uint32_t)pages);
	pl011_puts(PL011_BASE, " pages\n");
}

/*
 * Whether a range of RAM may be kept for the panic log (fdt.h): every byte
 * of it inside the /memory banks, and none inside what the firmware
 * reserved, the /reserved-memory children and the memory reservation block
 * alike. The tree may say less than it knows: a full list of banks or of
 * reserved regions, or of reservations, is refused, since what it does not
 * tell may be sitting on the range.
 */
int fdt_paniclog_ram(const struct fdt *fdt, uint64_t start, uint64_t size, const char **refusal)
{
	struct fdt_region banks[FDT_MAX_BANKS];
	uint64_t cursor = start;
	int count;
	int i;

	*refusal = "no tree";
	if (fdt == 0 || fdt_root(fdt) < 0 || size == 0u || start + size < start) {
		return 0;
	}
	*refusal = "the tree has no /memory bank";
	count = fdt_memory_banks(fdt, banks, FDT_MAX_BANKS);
	if (count == 0) {
		return 0;
	}
	if (count == FDT_MAX_BANKS) {
		*refusal = "the tree does not say all of its /memory banks";
		return 0;
	}
	/* The banks that hold the range, from its start up: each must begin where
	 * the last one ended inside it. */
	while (cursor < start + size) {
		int found = 0;

		for (i = 0; i < count && found == 0; i++) {
			uint64_t bank_start;
			uint64_t bank_end;

			region_bounds(&banks[i], &bank_start, &bank_end);
			if (bank_start <= cursor && cursor < bank_end) {
				cursor = bank_end;
				found = 1;
			}
		}
		if (found == 0) {
			*refusal = "part of it is no RAM";
			return 0;
		}
	}
	*refusal = "the firmware reserved part of it";
	count = fdt_reserved_regions(fdt, banks, FDT_MAX_BANKS);
	if (count == FDT_MAX_BANKS) {
		*refusal = "the tree does not say all of its /reserved-memory children";
		return 0;
	}
	for (i = 0; i < count; i++) {
		uint64_t reserved_start;
		uint64_t reserved_end;

		region_bounds(&banks[i], &reserved_start, &reserved_end);
		if (reserved_start < start + size && start < reserved_end) {
			return 0;
		}
	}
	count = fdt_reserved(fdt, banks, FDT_MAX_BANKS);
	if (count == FDT_MAX_BANKS) {
		*refusal = "the tree does not say all of its memory reservations";
		return 0;
	}
	for (i = 0; i < count; i++) {
		if (banks[i].start < start + size && start < banks[i].start + banks[i].size) {
			return 0;
		}
	}
	*refusal = "";
	return 1;
}

/* Effective cells of a node as "address/size" in decimal, or "absent". */
/* ---- The framebuffer the bootloader sets ---- */

static int is_blank(uint8_t c)
{
	return c == ' ' || c == '\t';
}

/* The text of a log, from where a scan is to the end of its line. */
struct fdt_scan {
	const uint8_t *p;
	const uint8_t *end;
};

/* The next token of the line: from the first byte that is not a blank to the
 * next one. */
static int scan_token(struct fdt_scan *s, const uint8_t **text, uint32_t *length)
{
	while (s->p < s->end && is_blank(*s->p)) {
		s->p++;
	}
	if (s->p == s->end) {
		return 0;
	}
	*text = s->p;
	while (s->p < s->end && !is_blank(*s->p)) {
		s->p++;
	}
	*length = (uint32_t)(s->p - *text);
	return 1;
}

static int token_is(const uint8_t *text, uint32_t length, const char *word)
{
	uint32_t i;

	for (i = 0; i < length && word[i] != '\0'; i++) {
		if (text[i] != (uint8_t)word[i]) {
			return 0;
		}
	}
	return i == length && word[i] == '\0';
}

static int scan_word(struct fdt_scan *s, const char *word)
{
	const uint8_t *text;
	uint32_t length;

	return scan_token(s, &text, &length) && token_is(text, length, word);
}

/* A decimal number of 32 bits. */
static int parse_decimal(const uint8_t *text, uint32_t length, uint32_t *out)
{
	uint32_t value = 0;
	uint32_t i;

	if (length == 0u || length > 10u) {
		return 0;
	}
	for (i = 0; i < length; i++) {
		uint32_t digit = (uint32_t)(text[i] - '0');

		if (text[i] < '0' || text[i] > '9' || value > (UINT32_MAX - digit) / 10u) {
			return 0;
		}
		value = value * 10u + digit;
	}
	*out = value;
	return 1;
}

/* A decimal number, the whole of a token. */
static int scan_decimal(struct fdt_scan *s, uint32_t *out)
{
	const uint8_t *text;
	uint32_t length;

	return scan_token(s, &text, &length) && parse_decimal(text, length, out);
}

/* An address in hexadecimal, with or without "0x": 64 bits at most. */
static int scan_hex(struct fdt_scan *s, uint64_t *out)
{
	const uint8_t *text;
	uint64_t value = 0;
	uint32_t length;
	uint32_t i;

	if (!scan_token(s, &text, &length)) {
		return 0;
	}
	i = length >= 2u && text[0] == '0' && text[1] == 'x' ? 2u : 0u;
	if (length == i || length - i > 16u) {
		return 0;
	}
	for (; i < length; i++) {
		uint8_t c = text[i];
		uint32_t digit;

		if (c >= '0' && c <= '9') {
			digit = (uint32_t)(c - '0');
		} else if (c >= 'a' && c <= 'f') {
			digit = (uint32_t)(c - 'a') + 10u;
		} else if (c >= 'A' && c <= 'F') {
			digit = (uint32_t)(c - 'A') + 10u;
		} else {
			return 0;
		}
		value = (value << 4) | digit;
	}
	*out = value;
	return 1;
}

/* "widthxheight", in decimal. */
static int scan_size(struct fdt_scan *s, uint32_t *width, uint32_t *height)
{
	const uint8_t *text;
	uint32_t length;
	uint32_t i;

	if (!scan_token(s, &text, &length)) {
		return 0;
	}
	for (i = 0; i < length && text[i] != 'x'; i++) {
		;
	}
	return i < length && parse_decimal(text, i, width) &&
	       parse_decimal(text + i + 1u, length - i - 1u, height);
}

/*
 * What follows "FB0", to the end of the text it is given:
 * "disp <n> max-fb <n> <width>x<height> stride <n> base <address>".
 * 1 if read, else -1 and fb->refusal says why.
 */
static int scan_statement(struct fdt_scan *s, struct fdt_framebuffer *fb)
{
	uint32_t number;
	uint64_t depth;

	if (!scan_word(s, "disp") || !scan_decimal(s, &number) || !scan_word(s, "max-fb") ||
	    !scan_decimal(s, &number) || !scan_size(s, &fb->width, &fb->height) ||
	    !scan_word(s, "stride") || !scan_decimal(s, &fb->stride) || !scan_word(s, "base") ||
	    !scan_hex(s, &fb->base)) {
		return -1;
	}
	while (s->p < s->end && is_blank(*s->p)) {
		s->p++;
	}
	if (s->p != s->end || fb->width == 0u || fb->height == 0u || fb->stride == 0u ||
	    fb->stride % fb->width != 0u) {
		return -1;
	}
	depth = (uint64_t)fb->stride * 8u / fb->width;
	if (depth != 16u && depth != 32u) {
		fb->refusal = "a depth the loader does not hand to the kernel";
		return -1;
	}
	fb->depth = (uint32_t)depth;
	return 1;
}

/* A 32-bit little-endian number, as the headers of the log hold them. */
static uint32_t read_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/*
 * The 12 bytes that open a record of the log: the time in microseconds, the
 * flags, then 0x00010000, each little-endian (docs/facts.md, "The log of the
 * bootloader"). The text of the record follows, up to the next record's.
 */
static int log_record_header(const uint8_t *p, const uint8_t *end)
{
	if (end < p + FDT_LOG_RECORD || p[5] != 0u || p[7] != 0u || p[8] != 0u || p[9] != 0u ||
	    p[10] != 1u || p[11] != 0u) {
		return 0;
	}
	return 1;
}

/*
 * What follows "FB0" in a record that starts with it, to the next record:
 * "disp <n> max-fb <n> <width>x<height> stride <n> base <address>".
 * The next record is looked for up to log_end: the line the scanner was
 * given ends inside its header, which holds bytes 0. 1 if read, else -1 and
 * fb->refusal says why. *next is the next record. statement is the record's
 * first byte, so its header lies FDT_LOG_RECORD bytes before it; the next
 * record's time cannot be less than its own.
 */
static int scan_record(struct fdt_scan *s, const uint8_t *statement, const uint8_t *log_end,
		       struct fdt_framebuffer *fb, const uint8_t **next)
{
	/* The next record is looked for from where the scanner is, "FB0" read, to
	 * the end of the line or FDT_FB_STATEMENT_MAX bytes on. */
	const uint8_t *limit =
	    s->end < s->p + FDT_FB_STATEMENT_MAX ? s->end : s->p + FDT_FB_STATEMENT_MAX;
	const uint8_t *p;
	uint32_t time = read_le32(statement - FDT_LOG_RECORD);

	for (p = s->p; p < limit; p++) {
		if (log_record_header(p, log_end) && read_le32(p) >= time) {
			break;
		}
	}
	/*
	 * The next record's time comes first, its low byte in front: a 0x0A there, or
	 * a 0x0D before a 0, looks like the end of the line, which then stops just
	 * before the record (one boot in 256: a black screen on 2026-12-22,
	 * logs/uart_20261222-022255.log).
	 */
	if (p == limit && limit == s->end && log_record_header(p, log_end) &&
	    read_le32(p) >= time) {
		s->end = p;
		*next = p;
		return scan_statement(s, fb);
	}
	if (p == limit) {
		/*
		 * No record follows. When the line ends at a byte 0 that the log
		 * holds, within the bytes a statement may take, that byte ends the
		 * text: the statement was the last record the bootloader wrote
		 * (the board, 2026-12-08, logs/uart_20261208-022611.log). It is read
		 * there, and the address must then be a multiple of 4 KiB, which a
		 * digit run on from the bytes after it would not keep unless it is
		 * a 0 (and the address 16 times too high is refused where the
		 * framebuffer is placed). A line that ends at the end of the log,
		 * at a newline, or past those bytes is still refused.
		 */
		if (s->end <= s->p + FDT_FB_STATEMENT_MAX && s->end < log_end && *s->end == 0u) {
			struct fdt_scan rest = *s;

			if (scan_statement(&rest, fb) > 0 && (fb->base & 0xFFFu) == 0u) {
				*s = rest;
				*next = s->end;
				return 1;
			}
			fb->base = 0;
			fb->width = fb->height = fb->stride = fb->depth = 0;
		}
		fb->refusal = "no record of the log follows the statement";
		*next = limit; /* what was searched is left for the report */
		return -1;
	}
	*next = p;
	s->end = p;
	return scan_statement(s, fb);
}

/* Keeps the statement for the report: its bytes from the first to the end of
 * its line, as they are. */
static void keep_statement(struct fdt_framebuffer *out, const uint8_t *statement,
			   const uint8_t *end, uint32_t at)
{
	uint32_t i;

	out->at = at;
	for (i = 0; i < FDT_FB_STATEMENT_MAX && statement + i < end; i++) {
		out->statement[i] = statement[i];
	}
	out->statement[i] = 0;
}

int fdt_fb_from_log(const uint8_t *log, uint32_t size, struct fdt_framebuffer *out)
{
	const uint8_t *log_end = log + size;
	const uint8_t *p = log;
	int result = 0;

	out->status = FDT_FB_NONE;
	out->refusal = "the log of the bootloader states no framebuffer";
	out->base = 0;
	out->width = out->height = out->stride = out->depth = 0;
	out->statement[0] = 0;
	out->at = 0;
	out->in_tree = 0;
	while (p < log_end && result == 0) {
		struct fdt_scan line;
		const uint8_t *next;
		const uint8_t *text;
		const uint8_t *end = p;
		uint32_t length;

		/* A byte 0 or a newline ends a line: the headers hold zeros, so the
		 * text of a record is a line of its own. */
		while (end < log_end && *end != '\n' && *end != '\0') {
			end++;
		}
		line.p = p;
		line.end = end;
		/* A carriage return before the end of the line is not part of it. */
		while (line.end > line.p && line.end[-1] == '\r') {
			line.end--;
		}
		while (result == 0 && scan_token(&line, &text, &length)) {
			if (!token_is(text, length, "FB0") || text < log + FDT_LOG_RECORD ||
			    !log_record_header(text - FDT_LOG_RECORD, log_end)) {
				continue; /* not the start of a record */
			}
			/* What the statement says so far is left in *out when it cannot be
			 * read to its end. */
			out->refusal = "a line FB0 the loader cannot read";
			out->base = 0;
			out->width = out->height = out->stride = out->depth = 0;
			result = scan_record(&line, text, log_end, out, &next);
			out->status = result > 0 ? FDT_FB_OK : FDT_FB_REFUSED;
			keep_statement(out, text, next, (uint32_t)(text - log));
		}
		p = end < log_end ? end + 1u : log_end;
	}
	return result;
}

int fdt_bootloader_log(const struct fdt *fdt, struct fdt_region *out, const char **refusal)
{
	struct fdt_region banks[FDT_MAX_BANKS];
	struct fdt_prop log;
	uint64_t first = 0;
	uint64_t top = 0;
	uint32_t offset;
	int nbanks;
	int node;
	int i;

	*refusal = "the tree has no /chosen/log";
	if (fdt == 0 || (node = fdt_path(fdt, "/chosen")) < 0 ||
	    fdt_prop(fdt, node, "log", &log) == 0) {
		return 0;
	}
	*refusal = "/chosen/log is not two 32-bit numbers";
	if (log.len != 8) {
		return 0;
	}
	offset = prop_offset(fdt, &log);
	out->start = read_cells(fdt, offset, 1u);
	out->size = read_cells(fdt, offset + 4u, 1u);
	*refusal = "/chosen/log is empty, longer than the reader scans, or wraps";
	if (out->size == 0u || out->size > FDT_LOG_MAX || out->start + out->size < out->start) {
		return 0;
	}
	*refusal = "/chosen/log is not within the RAM of the tree";
	nbanks = fdt_memory_banks(fdt, banks, FDT_MAX_BANKS);
	if (nbanks <= 0 || nbanks == FDT_MAX_BANKS) {
		return 0;
	}
	region_bounds(&banks[0], &first, &top);
	for (i = 1; i < nbanks; i++) {
		uint64_t start;
		uint64_t end;

		region_bounds(&banks[i], &start, &end);
		if (start < first) {
			first = start;
		}
		if (end > top) {
			top = end;
		}
	}
	return out->start >= first && out->start + out->size <= top;
}

/* A property of four bytes, as one number; 0 if the node has no such property. */
static int prop_u32(const struct fdt *fdt, int node, const char *name, uint32_t *value)
{
	struct fdt_prop prop;

	if (fdt_prop(fdt, node, name, &prop) == 0 || prop.len != 4) {
		return 0;
	}
	*value = get32(fdt, prop_offset(fdt, &prop));
	return 1;
}

int fdt_fb_from_tree(const struct fdt *fdt, struct fdt_framebuffer *out)
{
	struct fdt_prop prop;
	struct fdt_region region;
	uint32_t address_cells;
	uint32_t size_cells;
	int node;
	int parent;

	out->status = FDT_FB_NONE;
	out->refusal = "the tree has no node simple-framebuffer";
	out->base = 0;
	out->width = out->height = out->stride = out->depth = 0;
	out->statement[0] = 0;
	out->at = 0;
	out->in_tree = 0;
	node = find_compatible(fdt, "simple-framebuffer");
	if (node < 0) {
		return 0;
	}
	out->in_tree = 1;
	out->refusal = "its reg cannot be read";
	parent = parent_of(fdt, node);
	address_cells = fdt_cells(fdt, parent, "#address-cells", FDT_ADDRESS_CELLS);
	size_cells = fdt_cells(fdt, parent, "#size-cells", FDT_SIZE_CELLS);
	if (fdt_regions(fdt, node, "reg", &region, 1, address_cells, size_cells) != 1) {
		return -1;
	}
	out->refusal = "its width, height or stride cannot be read";
	if (!prop_u32(fdt, node, "width", &out->width) ||
	    !prop_u32(fdt, node, "height", &out->height) ||
	    !prop_u32(fdt, node, "stride", &out->stride)) {
		return -1;
	}
	out->refusal = "a format the loader does not hand to the kernel";
	if (fdt_prop(fdt, node, "format", &prop) == 0 ||
	    (!prop_is_string(&prop, "a8r8g8b8") && !prop_is_string(&prop, "x8r8g8b8"))) {
		return -1;
	}
	out->refusal = "a size the loader cannot read";
	if (out->width == 0u || out->height == 0u || out->stride == 0u ||
	    out->stride % out->width != 0u) {
		return -1;
	}
	out->depth = 32u;
	out->base = region.start;
	out->refusal = "the pixels do not hold in its reg";
	if ((uint64_t)out->height * out->stride > region.size) {
		return -1;
	}
	return 1;
}

int fdt_framebuffer_placed(struct fdt_framebuffer *fb, uint64_t ram_end,
			   const struct fdt_withheld *withheld)
{
	uint64_t fb_end = fb->base + (uint64_t)fb->height * fb->stride;
	int count =
	    withheld->count > 0 && withheld->count <= FDT_MAX_WITHHELD ? withheld->count : 0;
	int i;

	fb->refusal = "its address is not a multiple of four";
	if ((fb->base & 3u) != 0u) {
		return 0;
	}
	fb->refusal = "its size does not fit in memory";
	if (fb_end < fb->base) {
		return 0;
	}
	/* Above the window the kernel is given: nothing of the kernel's goes there. */
	if (fb->base >= ram_end) {
		return 1;
	}
	for (i = 0; i < count; i++) {
		const struct fdt_region *range = &withheld->ranges[i];

		if (fb->base >= range->start && fb_end <= range->start + range->size) {
			return 1;
		}
	}
	fb->refusal = "memory the kernel would allocate";
	return 0;
}

void fdt_framebuffer_in(const uint8_t *log, uint32_t size, uint64_t ram_end,
			const struct fdt_withheld *withheld, struct fdt_framebuffer *out)
{
	if (fdt_fb_from_log(log, size, out) <= 0) {
		return;
	}
	out->status =
	    fdt_framebuffer_placed(out, ram_end, withheld) != 0 ? FDT_FB_OK : FDT_FB_REFUSED;
}

void fdt_framebuffer(const struct fdt *fdt, uint64_t ram_end, const struct fdt_withheld *withheld,
		     struct fdt_framebuffer *out)
{
	struct fdt_region log;
	const char *refusal = "";
	int result;

	out->status = FDT_FB_NONE;
	out->refusal = "the tree has no /chosen/log";
	out->in_tree = 0;
	if (fdt_bootloader_log(fdt, &log, &out->refusal)) {
		fdt_framebuffer_in((const uint8_t *)(uintptr_t)log.start, (uint32_t)log.size,
				   ram_end, withheld, out);
		if (out->status != FDT_FB_NONE) {
			return; /* the log states one, handed over or refused: it stands */
		}
		refusal = out->refusal;
	}
	/* No log, or none stated in it: a node of the tree may describe one, which
	 * the loader may be unable to read, or the kernel be unable to draw in. */
	result = fdt_fb_from_tree(fdt, out);
	if (result > 0) {
		out->status = fdt_framebuffer_placed(out, ram_end, withheld) != 0 ? FDT_FB_OK
										  : FDT_FB_REFUSED;
	} else if (result < 0) {
		out->status = FDT_FB_REFUSED;
	} else if (refusal[0] != '\0' && out->status == FDT_FB_NONE) {
		out->refusal = refusal; /* a log and no node: what the log says stands */
	}
}

void fdt_framebuffer_report(const struct fdt_framebuffer *fb)
{
	uint32_t i;

	pl011_puts(PL011_BASE, "fb:      ");
	if (fb->status == FDT_FB_OK) {
		pl011_put_hex(PL011_BASE, (uintptr_t)fb->base);
		pl011_puts(PL011_BASE, " ");
		report_decimal(fb->width);
		pl011_putc(PL011_BASE, 'x');
		report_decimal(fb->height);
		pl011_putc(PL011_BASE, 'x');
		report_decimal(fb->depth);
		pl011_puts(PL011_BASE, ", stride ");
		report_decimal(fb->stride);
		pl011_puts(PL011_BASE, fb->in_tree ? ", from the tree's simple-framebuffer\n"
						   : ", from the bootloader's log\n");
		return;
	}
	if (fb->status == FDT_FB_REFUSED) {
		pl011_puts(PL011_BASE, "refused");
		if (fb->base != 0u) {
			pl011_puts(PL011_BASE, " ");
			report_range(
			    &(struct fdt_region){fb->base, (uint64_t)fb->height * fb->stride});
		}
		pl011_puts(PL011_BASE, ": ");
	} else {
		pl011_puts(PL011_BASE, "none: ");
	}
	pl011_puts(PL011_BASE, fb->refusal);
	if (fb->statement[0] != 0u) {
		/* What the log holds, for the one who reads a refusal. */
		pl011_puts(PL011_BASE, " at ");
		pl011_put_hex(PL011_BASE, fb->at);
		pl011_puts(PL011_BASE, ": \"");
		for (i = 0; fb->statement[i] != 0u; i++) {
			uint8_t c = fb->statement[i];

			if (c >= 0x20u && c < 0x7fu) {
				pl011_putc(PL011_BASE, (char)c);
			} else {
				/* A byte that is not text, as an escape. */
				pl011_puts(PL011_BASE, "\\x");
				pl011_putc(PL011_BASE, "0123456789abcdef"[c >> 4]);
				pl011_putc(PL011_BASE, "0123456789abcdef"[c & 0xfu]);
			}
		}
		pl011_putc(PL011_BASE, '"');
	}
	pl011_puts(PL011_BASE, "\n");
}

static void report_cells(const struct fdt *fdt, int node)
{
	if (node < 0) {
		pl011_puts(PL011_BASE, "absent");
		return;
	}
	report_decimal(fdt_cells(fdt, node, "#address-cells", FDT_ADDRESS_CELLS));
	pl011_putc(PL011_BASE, '/');
	report_decimal(fdt_cells(fdt, node, "#size-cells", FDT_SIZE_CELLS));
}

/* The NUL-separated strings of a property, separated by spaces. */
static void report_strings(const struct fdt_prop *prop)
{
	char text[129];
	int i;

	if (prop->len == 0) {
		pl011_puts(PL011_BASE, "empty");
		return;
	}
	for (i = 0; i < prop->len && i < (int)sizeof(text) - 1; i++) {
		text[i] = prop->data[i] != 0 ? (char)prop->data[i] : ' ';
	}
	while (i > 0 && text[i - 1] == ' ') {
		i--; /* the separator of a last string that is not printed */
	}
	text[i] = '\0';
	pl011_puts(PL011_BASE, text);
}

/* A string property of a node, or "absent". */
static void report_string_value(const struct fdt *fdt, int node, const char *name)
{
	struct fdt_prop prop;

	if (fdt_prop(fdt, node, name, &prop) == 0) {
		pl011_puts(PL011_BASE, "absent");
	} else {
		report_strings(&prop);
	}
}

/* /psci: the conduit the other cores are started through. */
static void report_psci(const struct fdt *fdt)
{
	int node = fdt_path(fdt, "/psci");

	if (node < 0) {
		pl011_puts(PL011_BASE, "fdt:     psci absent\n");
		return;
	}
	pl011_puts(PL011_BASE, "fdt:     psci method ");
	report_string_value(fdt, node, "method");
	pl011_puts(PL011_BASE, " compatible ");
	report_string_value(fdt, node, "compatible");
	pl011_puts(PL011_BASE, "\n");
}

/* Every cpu node under /cpus: its core number, how it is started, its state. */
static void report_cpus(const struct fdt *fdt)
{
	struct fdt_prop prop;
	uint64_t address;
	uint32_t cursor = 0;
	int cpus = fdt_path(fdt, "/cpus");
	int found = 0;
	int node;

	if (cpus < 0) {
		pl011_puts(PL011_BASE, "fdt:     cpus absent\n");
		return;
	}
	while ((node = fdt_children(fdt, cpus, &cursor)) >= 0) {
		if (fdt_prop(fdt, node, "device_type", &prop) == 0 ||
		    !prop_is_string(&prop, "cpu")) {
			continue; /* cpu-map and the like */
		}
		found = 1;
		pl011_puts(PL011_BASE, "fdt:     cpu ");
		pl011_puts(PL011_BASE, fdt_name(fdt, node));
		pl011_puts(PL011_BASE, " reg ");
		if (node_address(fdt, node, &address) != 0) {
			pl011_put_hex(PL011_BASE, (uintptr_t)address);
		} else {
			pl011_puts(PL011_BASE, "absent");
		}
		pl011_puts(PL011_BASE, " enable-method ");
		report_string_value(fdt, node, "enable-method");
		pl011_puts(PL011_BASE, " state ");
		report_string_value(fdt, node, "status");
		pl011_puts(PL011_BASE, "\n");
	}
	if (found == 0) {
		pl011_puts(PL011_BASE, "fdt:     cpu absent\n");
	}
}

/*
 * The interrupt of the console: the first node whose "compatible" holds
 * "arm,pl011", the one the kernel takes for its console (patch 0014). Its
 * "interrupts" are read with the #interrupt-cells of its interrupt parent,
 * the "interrupt-parent" of the node or of its nearest ancestor. With three
 * cells the first is 0 for a shared peripheral interrupt of the GIC, whose
 * INTIDs start at 32.
 */
static void report_uart(const struct fdt *fdt)
{
	struct fdt_prop prop;
	struct fdt_prop parent;
	uint32_t cells = FDT_INTERRUPT_CELLS;
	uint32_t count;
	uint32_t i;
	int controller = -1;
	int declared;
	int uart = find_compatible(fdt, "arm,pl011");

	if (uart < 0) {
		pl011_puts(PL011_BASE, "fdt:     uart absent\n");
		pl011_puts(PL011_BASE, "fdt:     uart intid: absent\n");
		return;
	}
	if (inherited_prop(fdt, uart, "interrupt-parent", &parent) >= 0 && parent.len == 4) {
		controller = find_phandle(fdt, get32(fdt, prop_offset(fdt, &parent)));
	}
	declared = controller >= 0 && fdt_prop(fdt, controller, "#interrupt-cells", &parent) != 0 &&
		   parent.len == 4 && get32(fdt, prop_offset(fdt, &parent)) >= 1u &&
		   get32(fdt, prop_offset(fdt, &parent)) <= FDT_MAX_CELLS;
	if (declared) {
		cells = get32(fdt, prop_offset(fdt, &parent));
	}

	pl011_puts(PL011_BASE, "fdt:     uart ");
	pl011_puts(PL011_BASE, fdt_name(fdt, uart));
	pl011_puts(PL011_BASE, " interrupts ");
	if (fdt_prop(fdt, uart, "interrupts", &prop) == 0) {
		pl011_puts(PL011_BASE, "absent");
	} else {
		/* The first interrupt: cells cells, or all the property holds. */
		count = (uint32_t)prop.len / 4u;
		if (count > cells) {
			count = cells;
		}
		for (i = 0; i < count; i++) {
			if (i != 0) {
				pl011_putc(PL011_BASE, ' ');
			}
			report_decimal(get32(fdt, prop_offset(fdt, &prop) + 4u * i));
		}
	}
	pl011_puts(PL011_BASE, " interrupt-cells ");
	report_decimal(cells);
	if (!declared) {
		pl011_puts(PL011_BASE, " (default)");
	}
	pl011_puts(PL011_BASE, "\n");

	pl011_puts(PL011_BASE, "fdt:     uart intid: ");
	if (cells == FDT_INTERRUPT_CELLS && fdt_prop(fdt, uart, "interrupts", &prop) != 0 &&
	    (uint32_t)prop.len >= 12u && get32(fdt, prop_offset(fdt, &prop)) == 0u) {
		report_decimal(get32(fdt, prop_offset(fdt, &prop) + 4u) + 32u);
	} else {
		pl011_puts(PL011_BASE, "absent");
	}
	pl011_puts(PL011_BASE, "\n");
}

void fdt_report(const struct fdt *fdt)
{
	struct fdt_region regions[FDT_MAX_BANKS];
	struct fdt_prop prop;
	uint64_t total = 0;
	uint32_t cursor = 0;
	int root = fdt_root(fdt);
	int reserved;
	int node;
	int count;
	int i;

	if (root < 0) {
		pl011_puts(PL011_BASE, "fdt:     no root node\n");
		return;
	}
	if (fdt_prop(fdt, root, "model", &prop) != 0) {
		report_string("fdt:     model ", &prop);
	}

	/* The cells every region below is read with, address / size, so that the
	 * log shows the tree the firmware built at boot. There is usually one
	 * memory node; a tree with more gets them all, separated by commas. */
	reserved = fdt_path(fdt, "/reserved-memory");
	cursor = 0;
	pl011_puts(PL011_BASE, "fdt:     cells root ");
	report_cells(fdt, root);
	pl011_puts(PL011_BASE, " memory ");
	for (count = 0; count < FDT_MAX_BANKS && (node = next_memory_node(fdt, root, &cursor)) >= 0;
	     count++) {
		if (count != 0) {
			pl011_puts(PL011_BASE, ",");
		}
		report_cells(fdt, node);
	}
	if (count == 0) {
		report_cells(fdt, -1);
	}
	pl011_puts(PL011_BASE, " reserved ");
	report_cells(fdt, reserved);
	pl011_puts(PL011_BASE, "\n");

	count = fdt_memory_banks(fdt, regions, FDT_MAX_BANKS);
	report_regions("fdt:     memory ", regions, count);
	for (i = 0; i < count; i++) {
		total += regions[i].size;
	}
	pl011_puts(PL011_BASE, "fdt:     memory total ");
	pl011_put_hex(PL011_BASE, (uintptr_t)total);
	pl011_puts(PL011_BASE, "\n");
	count = fdt_reserved_regions(fdt, regions, FDT_MAX_BANKS);
	report_regions("fdt:     reserved ", regions, count);
	count = fdt_reserved(fdt, regions, FDT_MAX_BANKS);
	report_regions("fdt:     memreserve ", regions, count);

	node = fdt_path(fdt, "/chosen");
	if (node >= 0 && fdt_prop(fdt, node, "bootargs", &prop) != 0) {
		report_string("fdt:     bootargs ", &prop);
	}

	/* What the kernel needs from the firmware: how the other cores are
	 * started, and the interrupt of the console. Read-only, for the log. */
	report_psci(fdt);
	report_cpus(fdt);
	report_uart(fdt);
}
