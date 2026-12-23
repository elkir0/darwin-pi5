// SPDX-License-Identifier: MIT
/* What v3d tells a shader of the length of a view of some of a texture's layers: the static
 * functions of Mesa's v3d_uniforms.c, with patch 0028 in. tests/test_metal_views.py runs it. */
#include PATCHED_FILE

#include <stdio.h>

static int failures;

static void expect(const char *what, uint32_t got, uint32_t want)
{
	if (got != want) {
		printf("%s: %u and not %u\n", what, got, want);
		failures++;
	}
}

static void look(enum pipe_texture_target resource, enum pipe_texture_target target, unsigned first,
		 unsigned last, uint32_t sampled, uint32_t stored)
{
	struct pipe_resource array = {
	    .target = resource, .width0 = 16, .height0 = 16, .depth0 = 1, .array_size = 12};
	struct pipe_sampler_view view = {.target = target, .texture = &array};
	struct v3d_texture_stateobj textures = {.textures = {&view}, .num_textures = 1};
	struct v3d_shaderimg_stateobj images = {0};
	char what[64];

	view.u.tex.first_layer = first;
	view.u.tex.last_layer = last;
	images.si[0].base.resource = &array;
	images.si[0].base.u.tex.first_layer = first;
	images.si[0].base.u.tex.last_layer = last;
	snprintf(what, sizeof(what), "sampled, %d as %d, %u to %u", resource, target, first, last);
	expect(what, get_texture_size(&textures, QUNIFORM_TEXTURE_ARRAY_SIZE, 0), sampled);
	snprintf(what, sizeof(what), "stored, %d as %d, %u to %u", resource, target, first, last);
	expect(what, get_image_size(&images, QUNIFORM_IMAGE_ARRAY_SIZE, 0), stored);
}

int main(void)
{
	look(PIPE_TEXTURE_2D_ARRAY, PIPE_TEXTURE_2D_ARRAY, 0, 11, 12, 12);
	look(PIPE_TEXTURE_2D_ARRAY, PIPE_TEXTURE_2D_ARRAY, 2, 5, 4, 4);
	look(PIPE_TEXTURE_2D_ARRAY, PIPE_TEXTURE_CUBE_ARRAY, 3, 8, 1, 6);
	look(PIPE_TEXTURE_CUBE_ARRAY, PIPE_TEXTURE_CUBE_ARRAY, 0, 11, 2, 2);
	look(PIPE_TEXTURE_CUBE_ARRAY, PIPE_TEXTURE_CUBE_ARRAY, 6, 11, 1, 1);
	/* (an image view does not say its target: cubes stay the unit of an array of them) */
	look(PIPE_TEXTURE_CUBE_ARRAY, PIPE_TEXTURE_2D_ARRAY, 1, 7, 7, 1);
	printf("%d wrong\n", failures);
	return failures != 0;
}
