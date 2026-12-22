/*
 * The modes our display offers with dtvfbmodes=1, in darwin-pi5: the core (see dtv_modes.h).
 *
 * SPDX-License-Identifier: MIT
 */

#include "dtv_modes.h"

#include <stddef.h>
#include <string.h>

/* The ID of a size is its place here, plus one: append, never reorder (WindowServer keeps the
 * mode a user chose).  16:9 first, then 16:10 and 4:3, which the HVS letterboxes. */
static const struct {
	uint32_t width, height;
} kSizes[DTV_MODES_MAX - 1u] = {
    {1600u, 900u}, {1280u, 720u}, {1440u, 900u}, {1280u, 800u}, {1024u, 768u},
};

void dtv_modes_build(struct dtv_modes *table, uint32_t width, uint32_t height)
{
	uint32_t i;

	memset(table, 0, sizeof(*table));
	if (width == 0u || height == 0u) {
		return;
	}
	table->mode[0].id = DTV_MODES_NATIVE_ID;
	table->mode[0].width = width;
	table->mode[0].height = height;
	table->mode[0].score = DTV_MODES_MAX;
	table->count = 1u;
	for (i = 0u; i < DTV_MODES_MAX - 1u; i++) {
		struct dtv_mode *m = &table->mode[table->count];

		if (kSizes[i].width > width || kSizes[i].height > height ||
		    (kSizes[i].width == width && kSizes[i].height == height)) {
			continue;
		}
		m->id = i + 1u;
		m->width = kSizes[i].width;
		m->height = kSizes[i].height;
		m->score = DTV_MODES_MAX - table->count;
		table->count++;
	}
}

const struct dtv_mode *dtv_modes_find(const struct dtv_modes *table, uint32_t id)
{
	uint32_t i;

	for (i = 0u; i < table->count; i++) {
		if (table->mode[i].id == id) {
			return &table->mode[i];
		}
	}
	return NULL;
}

const struct dtv_mode *dtv_modes_asked(const struct dtv_modes *table, uint64_t a, uint64_t b)
{
	uint64_t id = a != 0u ? a : b;

	if ((a != 0u && b != 0u) || id > UINT32_MAX) {
		return NULL;
	}
	return dtv_modes_find(table, (uint32_t)id);
}

void dtv_modes_picture(uint64_t surface_w, uint64_t surface_h, uint32_t rect_w, uint32_t rect_h,
		       uint64_t *width, uint64_t *height)
{
	bool rect = rect_w != 0u && rect_h != 0u;

	*width = rect && rect_w < surface_w ? rect_w : surface_w;
	*height = rect && rect_h < surface_h ? rect_h : surface_h;
}

bool dtv_modes_fits(uint64_t width, uint64_t height, uint64_t console_w, uint64_t console_h)
{
	return width >= 640u && height >= 480u && width <= console_w && height <= console_h;
}

int32_t dtv_modes_to_picture(int32_t v, int32_t origin, uint32_t shown, uint32_t size)
{
	int64_t scaled;

	if (shown == 0u) {
		return v;
	}
	scaled = ((int64_t)v - origin) * size;
	/* C divides towards zero: a cursor half out on the left or the top must not jump. */
	if (scaled < 0) {
		scaled -= (int64_t)shown - 1;
	}
	return (int32_t)(scaled / (int64_t)shown);
}
