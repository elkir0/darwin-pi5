/* dmode: the display modes CoreGraphics offers, and with W H the one to switch to. SPDX-License-Identifier: MIT */
#include <ApplicationServices/ApplicationServices.h>
#include <stdio.h>
#include <stdlib.h>
static void say(const char *w, CGDisplayModeRef m) {
	printf("%s %zux%zu pixels %zux%zu %.1f Hz id %d flags %#x usable %d\n", w, CGDisplayModeGetWidth(m), CGDisplayModeGetHeight(m),
	       CGDisplayModeGetPixelWidth(m), CGDisplayModeGetPixelHeight(m), CGDisplayModeGetRefreshRate(m), CGDisplayModeGetIODisplayModeID(m),
	       CGDisplayModeGetIOFlags(m), CGDisplayModeIsUsableForDesktopGUI(m));
}
int main(int argc, char **argv) {
	CGDirectDisplayID d = CGMainDisplayID(); CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d), pick = NULL;
	if (cur) say("now", cur);
	const void *k = kCGDisplayShowDuplicateLowResolutionModes, *v = kCFBooleanTrue;
	CFDictionaryRef o = CFDictionaryCreate(NULL, &k, &v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFArrayRef a = CGDisplayCopyAllDisplayModes(d, o); CFIndex n = a ? CFArrayGetCount(a) : 0; printf("%ld modes\n", (long)n);
	for (CFIndex i = 0; i < n; i++) {
		CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(a, i); say(" mode", m);
		if (argc > 2 && !pick && CGDisplayModeIsUsableForDesktopGUI(m) && CGDisplayModeGetPixelWidth(m) == strtoul(argv[1], 0, 0) && CGDisplayModeGetPixelHeight(m) == strtoul(argv[2], 0, 0)
		    && CGDisplayModeGetWidth(m) == CGDisplayModeGetPixelWidth(m)) pick = m;
	}
	if (argc <= 2) return 0;
	if (!pick) { printf("no such mode\n"); return 1; }
	CGDisplayConfigRef c; CGError e = CGBeginDisplayConfiguration(&c), e2 = CGConfigureDisplayWithDisplayMode(c, d, pick, NULL),
	       e3 = CGCompleteDisplayConfiguration(c, kCGConfigureForSession);
	printf("switch: begin %d configure %d complete %d\n", e, e2, e3);
	CGDisplayModeRef after = CGDisplayCopyDisplayMode(d); if (after) say("after", after);
	return e3;
}
