/*
 * answers_host.c: the rule table of answers.h (dtvmetal_auto=N), checked on the host by
 * tests/test_metal_answers.py: every image against every family and every bit, so that a
 * yes that spreads to another image or another family fails here.
 *
 * SPDX-License-Identifier: MIT
 */

#include "answers.h"

#include <stdio.h>

static unsigned checks, failed;

static void check(bool ok, const char *path, unsigned rules, bool apple2, long family)
{
	checks++;
	if (!ok) {
		failed++;
		printf("FAIL: %s, rules %u, apple2 %d, family %ld\n", path, rules, apple2, family);
	}
}

#define FRAMEWORKS "/System/Library/Frameworks/"
#define ELECTRON "/Applications/E.app/Contents/Frameworks/Electron Framework.framework/Versions/A/"

/* An image, the one bit that may give it a yes, and the families it then hears yes to. */
static const struct {
	const char *path;
	unsigned bit;
	long first, last;
	bool after_apple2; /* only once the program was told yes for Apple2 */
} table[] = {
    {"/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/MacOS/"
     "AppleMetalOpenGLRenderer",
     1, 1001, 1005, false},
    {FRAMEWORKS "WebKit.framework/Versions/A/Frameworks/libANGLE-shared.dylib", 2, 2002, 2002,
     false},
    {FRAMEWORKS "WebKit.framework/Versions/A/Frameworks/WebCore.framework/Versions/A/WebCore", 2,
     2002, 2002, false},
    {ELECTRON "Libraries/libGLESv2.dylib", 2, 2002, 2002, false},
    {ELECTRON "Electron Framework", 2, 2002, 2002, false},
    {"/System/Applications/Chess.app/Contents/MacOS/Chess", 8, 1001, 1002, false},
    {FRAMEWORKS "Metal.framework/Versions/A/Metal", 8, 1001, 1002, true},
    /* and those no rule is for */
    {FRAMEWORKS "QuartzCore.framework/Versions/A/QuartzCore", 0, 0, 0, false},
    {FRAMEWORKS "CoreImage.framework/Versions/A/CoreImage", 0, 0, 0, false},
    {FRAMEWORKS "MetalKit.framework/Versions/A/MetalKit", 0, 0, 0, false},
    {"/System/Library/PrivateFrameworks/VFX.framework/Versions/A/VFX", 0, 0, 0, false},
    {"/Applications/Chess.app/Contents/MacOS/Chess", 0, 0, 0, false},
    {"/Applications/F.app/Contents/MacOS/Framework", 0, 0, 0, false},
    {" Framework", 0, 0, 0, false},
    {"", 0, 0, 0, false},
    {NULL, 0, 0, 0, false},
};

int main(void)
{
	static const long families[] = {0,    1000, 1001, 1002, 1003, 1004, 1005,
					1006, 1007, 1008, 1009, 1010, 1011, 2001,
					2002, 2003, 3001, 3002, 3003, 5001, 5002};

	for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
		for (unsigned rules = 0; rules < 32; rules++) {
			for (size_t f = 0; f < 2 * sizeof(families) / sizeof(families[0]); f++) {
				long family = families[f / 2];
				bool apple2 = f % 2 != 0;
				bool want = (rules & table[i].bit) != 0 &&
					    family >= table[i].first && family <= table[i].last &&
					    (apple2 || !table[i].after_apple2);

				check(rw_auto_yes(rules, rw_image_of(table[i].path), apple2,
						  family) == want,
				      table[i].path != NULL ? table[i].path : "(no image)", rules,
				      apple2, family);
			}
		}
	}
	/* a list on the boot line takes its own rule away and no other */
	check(rw_auto_rules(31, RW_AUTO_MAC2) == 29, "a list wins", 31, false, 0);
	check(rw_auto_rules(0, 31) == 0, "no rule asked", 0, false, 0);
	printf("%u checks, %u failed\n", checks, failed);
	return failed != 0;
}
