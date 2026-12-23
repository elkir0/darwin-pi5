/*
 * dtv-display-keep: keeps the value of macOS's Underscan slider (System Settings > Displays) over a
 * restart.
 *
 * macOS 27.2.1 does not: on our board the slider's value never reaches WindowServer's file
 * (docs/facts.md). So it is kept in a file of our own, STATE, one line a display. launchd starts
 * this program at boot and each time WindowServer writes its settings, which it does within seconds
 * of a move of the slider; it runs for a second or two and ends.
 *
 * The first run of a window server gives each display its kept value. At boot that is before the
 * login, and the value holds through it. MARK says for which window server it was done.
 *
 * The runs after it keep the value in use, "Off" too: the user has moved the slider.
 *
 * Build for the guest:
 *   xcrun clang -arch arm64 -mmacosx-version-min=27.0 -Os -Wall -Wextra -framework CoreFoundation \
 *       -framework CoreGraphics -framework ColorSync -o dtv-display-keep dtv-display-keep.c
 *   codesign -s - dtv-display-keep
 * To stop it in the guest: launchctl disable system/com.darwintv.display-keep, then a restart.
 *
 * The idea, and the calls of SkyLight: Project Malum's malum-display-keep.c (b572b29, MIT, (c) 2026
 * cam396), which compares with macOS's own file instead.
 *
 * SPDX-License-Identifier: MIT
 */
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define KEEP_MAX 16

struct kept {
	unsigned count;
	struct {
		char uuid[37];
		double factor;
	} display[KEEP_MAX];
};

enum keep_action { KEEP_NOTHING, KEEP_GIVE, KEEP_TAKE };

/* The slider goes from 0.75, the smallest picture, to 1, "Off". */
static bool keep_valid(double factor)
{
	return factor >= 0.749 && factor <= 1.001;
}

static bool keep_differ(double a, double b)
{
	return a - b >= 0.001 || b - a >= 0.001;
}

/* live: the value in use; kept: ours, negative without one; given: this window server has had our
 * values. */
static enum keep_action keep_decide(double live, double kept, bool given)
{
	if (!keep_valid(live)) {
		return KEEP_NOTHING;
	}
	if (!given && kept >= 0) {
		return keep_differ(live, kept) ? KEEP_GIVE : KEEP_NOTHING;
	}
	return keep_differ(live, kept < 0 ? 1 : kept) ? KEEP_TAKE : KEEP_NOTHING;
}

/* A file that is not there, or lines that make no sense, are no kept values. */
static void keep_load(const char *path, struct kept *k)
{
	FILE *f = fopen(path, "r");
	char line[128];

	k->count = 0;
	while (f != NULL && k->count < KEEP_MAX && fgets(line, sizeof(line), f) != NULL) {
		if (sscanf(line, "%36s %lf", k->display[k->count].uuid,
			   &k->display[k->count].factor) == 2 &&
		    strlen(k->display[k->count].uuid) == 36 &&
		    keep_valid(k->display[k->count].factor)) {
			k->count++;
		}
	}
	if (f != NULL) {
		fclose(f);
	}
}

static double keep_get(const struct kept *k, const char *uuid)
{
	for (unsigned i = 0; i < k->count; i++) {
		if (strcmp(k->display[i].uuid, uuid) == 0) {
			return k->display[i].factor;
		}
	}
	return -1;
}

/* The display last moved comes first; the one longest unmoved makes room. */
static void keep_put(struct kept *k, const char *uuid, double factor)
{
	unsigned at = 0;

	while (at < k->count && strcmp(k->display[at].uuid, uuid) != 0) {
		at++;
	}
	if (at == k->count) {
		if (k->count < KEEP_MAX) {
			k->count++;
		} else {
			at--;
		}
	}
	memmove(&k->display[1], &k->display[0], at * sizeof(k->display[0]));
	snprintf(k->display[0].uuid, sizeof(k->display[0].uuid), "%s", uuid);
	k->display[0].factor = factor;
}

/* A new file moved over the old one: a power cut leaves one of the two whole. */
static bool keep_write(const char *path, const char *text)
{
	char tmp[256];
	const size_t size = strlen(text);
	int fd;
	bool good;

	if (snprintf(tmp, sizeof(tmp), "%s.new", path) >= (int)sizeof(tmp) ||
	    (fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644)) < 0) {
		return false;
	}
	good = write(fd, text, size) == (ssize_t)size && fsync(fd) == 0;
	good = close(fd) == 0 && good && rename(tmp, path) == 0;
	if (!good) {
		unlink(tmp);
	}
	return good;
}

static bool keep_save(const char *path, const struct kept *k)
{
	char text[KEEP_MAX * 48] = "";
	size_t used = 0;

	for (unsigned i = 0; i < k->count; i++) {
		used += (size_t)snprintf(text + used, sizeof(text) - used, "%s %.4f\n",
					 k->display[i].uuid, k->display[i].factor);
	}
	return keep_write(path, text);
}

#ifndef DTV_DISPLAY_KEEP_TEST
#include <ColorSync/ColorSync.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <dlfcn.h>
#include <libproc.h>
#include <sys/sysctl.h>

#define DIR "/Library/Application Support/DarwinTV"
#define STATE DIR "/underscan"
#define MARK "/private/var/run/dtv-display-keep"
#define TRIES 400 /* of 0.3 s: WindowServer may start late */

/* The window server that runs, as "BOOT PID": at a logout, or after a crash, another one starts,
 * and at "Off". */
static bool window_server(char *who, size_t size)
{
	static pid_t pids[8192];
	char boot[64] = "";
	size_t bootsize = sizeof(boot);
	const int n = proc_listallpids(pids, sizeof(pids));

	if (sysctlbyname("kern.bootsessionuuid", boot, &bootsize, NULL, 0) != 0) {
		return false;
	}
	for (int i = 0; i < n; i++) {
		char name[64] = "";

		if (proc_name(pids[i], name, sizeof(name)) > 0 &&
		    strcmp(name, "WindowServer") == 0) {
			snprintf(who, size, "%s %d", boot, (int)pids[i]);
			return true;
		}
	}
	return false;
}

static bool mark_is(const char *who)
{
	char had[128] = "";
	FILE *f = fopen(MARK, "r");

	if (f != NULL) {
		if (fgets(had, sizeof(had), f) == NULL) {
			had[0] = 0;
		}
		fclose(f);
	}
	return strcmp(had, who) == 0;
}

static bool uuid_of(CGDirectDisplayID id, char *out, size_t size)
{
	CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(id);
	CFStringRef name = uuid != NULL ? CFUUIDCreateString(NULL, uuid) : NULL;
	const bool good =
	    name != NULL && CFStringGetCString(name, out, (CFIndex)size, kCFStringEncodingUTF8);

	if (name != NULL) {
		CFRelease(name);
	}
	if (uuid != NULL) {
		CFRelease(uuid);
	}
	return good;
}

int main(int argc, char **argv)
{
	const int tries = argc > 1 ? atoi(argv[1]) : 0;
	int (*get)(CGDirectDisplayID, float *);
	int (*set)(CGDirectDisplayID, float);
	CGDirectDisplayID ids[8];
	uint32_t count = 0;
	char who[128] = "";
	struct kept k;
	bool ready, given, moved;
	void *sky;

	alarm(60); /* a window server that never answers: the next change of its file starts another
		      run */
	sky = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_NOW);
	get = sky != NULL
		  ? (int (*)(CGDirectDisplayID, float *))dlsym(sky, "SLSDisplayGetUnderscan")
		  : NULL;
	set = sky != NULL ? (int (*)(CGDirectDisplayID, float))dlsym(sky, "SLSDisplaySetUnderscan")
			  : NULL;
	if (get == NULL || set == NULL) {
		return 1;
	}
	ready = window_server(who, sizeof(who)) &&
		CGGetOnlineDisplayList(8, ids, &count) == kCGErrorSuccess && count > 0;
	if (!ready) {
		char next[16];

		if (tries >= TRIES) {
			return 1;
		}
		/* from the beginning: a connection that failed stays so in this process */
		snprintf(next, sizeof(next), "%d", tries + 1);
		usleep(300000);
		execv(argv[0], (char *[]){argv[0], next, NULL});
		return 1;
	}
	keep_load(STATE, &k);
	given = mark_is(who);
	do { /* until the slider rests: a move that is still going on writes the file again and
		again */
		moved = false;
		for (uint32_t i = 0; i < count; i++) {
			char uuid[64];
			float live = -1;
			double kept;

			if (!uuid_of(ids[i], uuid, sizeof(uuid)) || get(ids[i], &live) != 0 ||
			    !keep_valid(live)) {
				printf("display %u does not answer\n", ids[i]);
				return 1; /* without the mark, as for a refused value */
			}
			kept = keep_get(&k, uuid);
			switch (keep_decide(live, kept, given)) {
			case KEEP_GIVE:
				if (set(ids[i], (float)kept) != 0 || get(ids[i], &live) != 0 ||
				    keep_differ(live, kept)) {
					printf("%s: %.4f is refused\n", uuid, kept);
					return 1; /* without the mark: the kept value stays, and the
						     next run tries again */
				}
				printf("%s: %.4f given back\n", uuid, kept);
				break;
			case KEEP_TAKE:
				keep_put(&k, uuid, live);
				mkdir(DIR, 0755);
				if (!keep_save(STATE, &k)) {
					perror(STATE);
					return 1;
				}
				printf("%s: %.4f kept\n", uuid, live);
				moved = true;
				break;
			case KEEP_NOTHING:
				break;
			}
		}
		if (!given && !keep_write(MARK, who)) {
			perror(MARK);
			return 1;
		}
		given = true;
		if (moved) {
			sleep(1);
		}
	} while (moved);
	return 0;
}
#endif
