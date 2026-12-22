/*
 * air_library.h: where the Metal plug-in finds libdtv-air.dylib.
 *
 * Next to itself first, in DtvMetal.bundle/Contents/Frameworks: macOS's Sandbox profiles let a program map
 * code from /Library/GPUBundles, and WindowServer's lets it map none from /usr/local/lib (ADR 0023).  The
 * library's older place is the answer when the bundle has none.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef DTV_AIR_LIBRARY_H
#define DTV_AIR_LIBRARY_H

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define DTV_AIR_LIBRARY_OLD "/usr/local/lib/libdtv-air.dylib"

/* The path for a plug-in at `plugin` (.../Contents/MacOS/DtvMetal), written to `path`; the old one when the
 * bundle holds no library or when the path has another shape. */
static inline const char *
dtv_air_library_beside(const char *plugin, char *path, size_t size)
{
	const char *macos = plugin != NULL ? strstr(plugin, "/Contents/MacOS/") : NULL;

	if (macos != NULL) {
		int n = snprintf(path, size, "%.*s/Contents/Frameworks/libdtv-air.dylib",
				 (int)(macos - plugin), plugin);

		if (n > 0 && (size_t)n < size && access(path, R_OK) == 0) {
			return path;
		}
	}
	return DTV_AIR_LIBRARY_OLD;
}

static inline const char *
dtv_air_library(char *path, size_t size)
{
	static const char here; /* an address of this plug-in */
	Dl_info info;

	return dtv_air_library_beside(dladdr(&here, &info) != 0 ? info.dli_fname : NULL, path, size);
}

#endif /* DTV_AIR_LIBRARY_H */
