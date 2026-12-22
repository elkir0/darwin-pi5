/*
 * answers.h: which image hears yes to a question about a GPU family, behind
 * dtvmetal_auto=N (tools/gpu/metal/README.md): the code that asks is known by the path of
 * the image it lies in, not by the name of the program that loaded it.
 *
 * Pure C, tested on the host (tests/answers_host.c here, tests/test_metal_answers.py). What each
 * image does with its yes: docs/research/2026-12-22-metal-answers-by-caller.md.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef RW_ANSWERS_H
#define RW_ANSWERS_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* the bits of dtvmetal_auto= */
enum {
	RW_AUTO_OPENGL = 1,
	RW_AUTO_MAC2 = 2,
	RW_AUTO_CORE_IMAGE = 4,
	RW_AUTO_APPLE2 = 8,
	RW_AUTO_PROCS = 16, /* every process: what no dtvmetal_procs= at all already gives */
};

enum rw_image {
	RW_IMAGE_OTHER,
	RW_IMAGE_OPENGL,     /* macOS's OpenGL renderer over Metal */
	RW_IMAGE_ANGLE,	     /* ANGLE, or the WebCore code that asks before it loads ANGLE */
	RW_IMAGE_SYSTEM_APP, /* the code of an application of macOS itself */
	RW_IMAGE_METAL,	     /* Metal, whose table of pixel formats asks on behalf of others */
};

static inline enum rw_image rw_image_of(const char *path)
{
	static const char apps[] = "/System/Applications/", chromium[] = " Framework";
	const char *name;
	size_t n;

	if (path == NULL) {
		return RW_IMAGE_OTHER;
	}
	name = strrchr(path, '/');
	name = name != NULL ? name + 1 : path;
	n = strlen(name);
	if (strcmp(name, "AppleMetalOpenGLRenderer") == 0) {
		return RW_IMAGE_OPENGL;
	}
	/* WebKit's, Electron's, and Chrome's, which is linked into "<product> Framework" */
	if (strcmp(name, "libANGLE-shared.dylib") == 0 || strcmp(name, "WebCore") == 0 ||
	    strcmp(name, "libGLESv2.dylib") == 0 ||
	    (n >= sizeof(chromium) && strcmp(name + n - (sizeof(chromium) - 1), chromium) == 0)) {
		return RW_IMAGE_ANGLE;
	}
	if (strcmp(name, "Metal") == 0) {
		return RW_IMAGE_METAL;
	}
	return strncmp(path, apps, sizeof(apps) - 1) == 0 ? RW_IMAGE_SYSTEM_APP : RW_IMAGE_OTHER;
}

/*
 * Whether a rule says yes; no rule: the device's own truthful answer. `apple2` is whether the
 * program has already been told yes for Apple2: Metal's table of formats must then agree with it.
 */
static inline bool rw_auto_yes(unsigned rules, enum rw_image image, bool apple2, long family)
{
	switch (image) {
	case RW_IMAGE_OPENGL:
		return (rules & RW_AUTO_OPENGL) != 0 && family >= 1001 && family <= 1005;
	case RW_IMAGE_ANGLE:
		return (rules & RW_AUTO_MAC2) != 0 && family == 2002;
	case RW_IMAGE_SYSTEM_APP:
		return (rules & RW_AUTO_APPLE2) != 0 && (family == 1001 || family == 1002);
	case RW_IMAGE_METAL:
		return (rules & RW_AUTO_APPLE2) != 0 && apple2 &&
		       (family == 1001 || family == 1002);
	case RW_IMAGE_OTHER:
		break;
	}
	return false;
}

/* The rules left once the lists that are on the boot line (a mask of the same bits) have won. */
static inline unsigned rw_auto_rules(unsigned asked, unsigned listed)
{
	return asked & ~listed;
}

#endif /* RW_ANSWERS_H */
