/*
 * dtv_v3d_clear.c: clear the Raspberry Pi 5 HDMI framebuffer through Mesa's
 * gallium v3d driver over DarwinTV's IOKit libdrm shim (dtvdrm).
 *
 * Usage: dtv-v3d-clear [RRGGBB]   (default: 3080ff)
 *
 * SPDX-License-Identifier: MIT
 */

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "drm-uapi/drm_fourcc.h"
#include "dtv_v3d_abi.h"
#include "dtvdrm.h"
#include "frontend/winsys_handle.h"
#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/driconf.h"
#include "util/macros.h"
#include "util/os_time.h"
#include "util/u_inlines.h"
#include "util/xmlconfig.h"
#include "v3d_drm_public.h"

static const driOptionDescription v3d_driconf[] = {
#include "v3d/driinfo_v3d.h"
};

static bool parse_hex_color(const char *arg, uint8_t *r_out, uint8_t *g_out, uint8_t *b_out)
{
	if (!arg || strlen(arg) != 6)
		return false;

	for (size_t i = 0; i < 6; i++) {
		if (!isxdigit((unsigned char)arg[i]))
			return false;
	}

	char *end = NULL;
	unsigned long val = strtoul(arg, &end, 16);
	if (!end || *end != '\0')
		return false;

	*r_out = (uint8_t)((val >> 16) & 0xffu);
	*g_out = (uint8_t)((val >> 8) & 0xffu);
	*b_out = (uint8_t)(val & 0xffu);
	return true;
}

static uint64_t elapsed_us(const struct timespec *start, const struct timespec *end)
{
	int64_t sec = (int64_t)end->tv_sec - (int64_t)start->tv_sec;
	int64_t nsec = (int64_t)end->tv_nsec - (int64_t)start->tv_nsec;
	if (nsec < 0) {
		sec -= 1;
		nsec += 1000000000LL;
	}
	if (sec < 0)
		return 0;
	return (uint64_t)sec * 1000000ULL + (uint64_t)(nsec / 1000LL);
}

int main(int argc, char **argv)
{
	/* Run by launchd with its output on /dev/console: one line at a time, so
	 * that what was printed reaches the serial line even if the run dies. */
	setvbuf(stdout, NULL, _IOLBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);

	const char *color_arg = "3080ff";
	if (argc == 2) {
		color_arg = argv[1];
	} else if (argc > 2) {
		fprintf(stderr, "usage: %s [RRGGBB]\n", argv[0]);
		return 1;
	}

	uint8_t r = 0, g = 0, b = 0;
	if (!parse_hex_color(color_arg, &r, &g, &b)) {
		fprintf(stderr, "dtv-v3d-clear: invalid colour '%s' (expected RRGGBB)\n",
			color_arg);
		return 1;
	}

	int rc = 1;
	int fd = -1;
	driOptionCache option_info;
	driOptionCache option_cache;
	bool options_initialized = false;
	struct pipe_screen *screen = NULL;
	struct pipe_context *pipe = NULL;
	struct pipe_resource *fb_res = NULL;
	struct pipe_fence_handle *fence = NULL;

	memset(&option_info, 0, sizeof(option_info));
	memset(&option_cache, 0, sizeof(option_cache));

	/* 1. Open DtvV3D and print ABI version. */
	fd = dtvdrm_open();
	if (fd < 0) {
		fprintf(stderr, "dtv-v3d-clear: dtvdrm_open failed: %s\n", strerror(errno));
		goto out;
	}

	uint32_t abi_version = 0;
	if (dtvdrm_get_version(fd, &abi_version) != 0) {
		fprintf(stderr, "dtv-v3d-clear: dtvdrm_get_version failed: %s\n", strerror(errno));
		goto out;
	}
	printf("dtv-v3d-clear: ABI version %u\n", abi_version);

	/* 2. Create Mesa v3d screen and Gallium context. */
	driParseOptionInfo(&option_info, v3d_driconf, ARRAY_SIZE(v3d_driconf));
	options_initialized = true;

	struct pipe_screen_config config = {
	    .driver_name_is_inferred = false,
	    .options = &option_cache,
	    .options_info = &option_info,
	};

	screen = v3d_drm_screen_create(fd, &config);
	if (!screen) {
		fprintf(stderr, "dtv-v3d-clear: v3d_drm_screen_create failed\n");
		goto out;
	}

	pipe = screen->context_create(screen, NULL, 0);
	if (!pipe) {
		fprintf(stderr, "dtv-v3d-clear: context_create failed\n");
		goto out;
	}

	/* 3. Query framebuffer geometry and import it as a linear render target. */
	struct dtv_v3d_fb fb;
	memset(&fb, 0, sizeof(fb));
	if (dtvdrm_open_fb(fd, &fb) != 0) {
		fprintf(stderr, "dtv-v3d-clear: dtvdrm_open_fb failed: %s\n", strerror(errno));
		goto out;
	}
	if (fb.width == 0 || fb.height == 0 || fb.stride < fb.width * 4u) {
		fprintf(stderr,
			"dtv-v3d-clear: invalid framebuffer geometry %ux%u stride %u fmt 0x%08x\n",
			fb.width, fb.height, fb.stride, fb.format);
		goto out;
	}

	enum pipe_format format = PIPE_FORMAT_B8G8R8A8_UNORM;
	if (fb.format != DTV_V3D_FORMAT_BGRA8888) {
		fprintf(stderr, "dtv-v3d-clear: unexpected framebuffer format 0x%08x\n", fb.format);
		goto out;
	}

	struct pipe_resource tmpl;
	memset(&tmpl, 0, sizeof(tmpl));
	tmpl.target = PIPE_TEXTURE_2D;
	tmpl.format = format;
	tmpl.width0 = fb.width;
	tmpl.height0 = fb.height;
	tmpl.depth0 = 1;
	tmpl.array_size = 1;
	tmpl.last_level = 0;
	tmpl.nr_samples = 0;
	tmpl.nr_storage_samples = 0;
	tmpl.usage = PIPE_USAGE_DEFAULT;
	tmpl.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SHARED | PIPE_BIND_LINEAR;

	struct winsys_handle whandle;
	memset(&whandle, 0, sizeof(whandle));
	whandle.type = WINSYS_HANDLE_TYPE_SHARED;
	whandle.handle = DTVDRM_FB_NAME;
	whandle.stride = fb.stride;
	whandle.offset = 0;
	whandle.format = format;
	whandle.modifier = DRM_FORMAT_MOD_LINEAR;

	fb_res = screen->resource_from_handle(screen, &tmpl, &whandle,
					      PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
	if (!fb_res) {
		fprintf(stderr, "dtv-v3d-clear: resource_from_handle failed\n");
		goto out;
	}

	/* 4. Bind framebuffer, clear, flush with fence, and wait. */
	struct pipe_framebuffer_state fb_state;
	memset(&fb_state, 0, sizeof(fb_state));
	fb_state.width = fb.width;
	fb_state.height = fb.height;
	fb_state.layers = 1;
	fb_state.nr_cbufs = 1;
	fb_state.cbufs[0].texture = fb_res;
	fb_state.cbufs[0].format = format;
	fb_state.cbufs[0].level = 0;
	fb_state.cbufs[0].first_layer = 0;
	fb_state.cbufs[0].last_layer = 0;

	pipe->set_framebuffer_state(pipe, &fb_state);

	union pipe_color_union clear_color;
	memset(&clear_color, 0, sizeof(clear_color));
	clear_color.f[0] = (float)r / 255.0f;
	clear_color.f[1] = (float)g / 255.0f;
	clear_color.f[2] = (float)b / 255.0f;
	clear_color.f[3] = 1.0f;

	struct timespec t0, t1;
	if (clock_gettime(CLOCK_MONOTONIC, &t0) != 0) {
		fprintf(stderr, "dtv-v3d-clear: clock_gettime(start) failed: %s\n",
			strerror(errno));
		goto out;
	}

	pipe->clear(pipe, PIPE_CLEAR_COLOR0, 0x0fu, 0u, NULL, &clear_color, 0.0, 0u);
	pipe->flush(pipe, &fence, 0);
	if (!fence) {
		fprintf(stderr, "dtv-v3d-clear: pipe->flush returned no fence\n");
		goto out;
	}

	if (!screen->fence_finish(screen, pipe, fence, OS_TIMEOUT_INFINITE)) {
		fprintf(stderr, "dtv-v3d-clear: fence_finish failed\n");
		goto out;
	}

	if (clock_gettime(CLOCK_MONOTONIC, &t1) != 0) {
		fprintf(stderr, "dtv-v3d-clear: clock_gettime(end) failed: %s\n", strerror(errno));
		goto out;
	}

	printf("clear+wait: %llu us\nok\n", (unsigned long long)elapsed_us(&t0, &t1));
	rc = 0;

out:
	if (fence && screen)
		screen->fence_reference(screen, &fence, NULL);
	if (pipe) {
		struct pipe_framebuffer_state empty_fb;
		memset(&empty_fb, 0, sizeof(empty_fb));
		pipe->set_framebuffer_state(pipe, &empty_fb);
	}
	if (fb_res)
		pipe_resource_reference(&fb_res, NULL);
	if (pipe)
		pipe->destroy(pipe);
	if (screen)
		screen->destroy(screen);
	if (options_initialized) {
		driDestroyOptionCache(&option_cache);
		driDestroyOptionInfo(&option_info);
	}
	if (fd >= 0)
		(void)dtvdrm_close(fd);
	return rc;
}
