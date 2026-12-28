/*
 * What a program that no entitlement helps gets from work_interval_ctl(2): AppKit asks for an
 * interval of the type CA_CLIENT in every application, at the first live scroll, and aborts the
 * application when it is refused.  And what it gets for one instance (a frame) of an interval: start,
 * update and finish, that AppKit's monitor of a scrolling asks for, and aborts on a refusal too.
 *
 *   xcrun clang -arch arm64 -o work_interval_guest work_interval_guest.c
 *
 * Run it on a Mac and on the Pi, and compare: work_interval_guest.expected is the answer of a Mac
 * (macOS 27.0.1).  As root it becomes an ordinary user first.
 */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
typedef struct work_interval *work_interval_t;
extern int work_interval_create(work_interval_t *, uint32_t);
extern int work_interval_destroy(work_interval_t);
extern int work_interval_notify_simple(work_interval_t, uint64_t, uint64_t, uint64_t);
#include <mach/mach_time.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
extern int posix_spawnattr_setprocesstype_np(posix_spawnattr_t *, int);
#define APP_DEFAULT 0x100 /* POSIX_SPAWN_PROC_TYPE_APP_DEFAULT */
static const char *me = "a program";
#define T(n) ((uint32_t)(n) << 28)
static const struct { const char *name; uint32_t flags; int keep; } ask[] = {
	{ "DEFAULT", 0, 0 }, { "DEFAULT joinable", 1, 0 }, { "DEFAULT joinable group", 3, 0 },
	{ "DEFAULT joinable group unrestricted", 7, 0 }, { "DEFAULT joinable unrestricted", 5, 0 },
	{ "COREAUDIO joinable group", T(1) | 3, 0 }, { "COREAUDIO joinable group unrestricted", T(1) | 7, 0 },
	{ "COREAUDIO joinable unrestricted", T(1) | 5, 0 }, { "RENDER_SERVER joinable", T(2) | 1, 0 },
	{ "RENDER_SERVER joinable group unrestricted", T(2) | 7, 0 }, { "HID joinable group unrestricted", T(4) | 7, 0 },
	{ "COREMEDIA joinable group unrestricted", T(5) | 7, 0 }, { "FRAME_COMPOSITOR joinable", T(7) | 1, 0 },
	{ "FRAME_COMPOSITOR joinable group unrestricted", T(7) | 7, 0 },
	{ "CA_CLIENT group", T(3) | 2, 0 }, { "CA_CLIENT group unrestricted", T(3) | 6, 0 },
	{ "CA_CLIENT unrestricted", T(3) | 4, 0 }, { "CA_CLIENT (as AppKit)", T(3), 1 }, { "CA_CLIENT again", T(3), 0 },
};
struct instance { uint64_t interval, id, start, finish, deadline, complexity; uint32_t flags, more; uint64_t told[5]; };
extern int work_interval_join(work_interval_t);
extern int work_interval_leave(void);
extern int __work_interval_ctl(uint32_t, uint64_t, void *, size_t);
static const char *ctl(uint32_t op, uint64_t id, void *arg, size_t len)
{
	errno = 0;
	return __work_interval_ctl(op, id, arg, len) == 0 ? "yes" : strerror(errno);
}
/* join: 0 does not adopt the interval, 1 does, 2 adopts it and leaves it again */
static void instance(const char *name, uint32_t flags, int join)
{
	static const char *const op[] = { "start", "update", "finish" };
	work_interval_t w = NULL;
	errno = 0;
	if (work_interval_create(&w, flags) != 0) { printf("wi: instance: %s: %s\n", name, strerror(errno)); return; }
	if (join && work_interval_join(w) != 0) printf("wi: instance: %s: not adopted: %s\n", name, strerror(errno));
	if (join == 2) work_interval_leave();
	const uint64_t n = mach_absolute_time(), id = ((uint64_t *)w)[1]; /* libsystem_kernel: the thread, then the number */
	struct instance i = { .interval = id, .start = n, .deadline = n + 400000, .flags = flags };
	_Static_assert(sizeof(i) == 96, "what libsystem_kernel hands over");
	printf("wi: instance: %s: start: %s, a number %s\n", name, ctl(6, id, &i, sizeof i), i.id ? "yes" : "no");
	const uint64_t first = i.id;
	if (first) { ctl(6, id, &i, sizeof i); printf("wi: instance: %s: start again: another number %s\n", name, i.id != first ? "yes" : "no"); }
	i.deadline += 1000; printf("wi: instance: %s: update: %s\n", name, ctl(7, id, &i, sizeof i));
	i.finish = mach_absolute_time(); printf("wi: instance: %s: finish: %s\n", name, ctl(8, id, &i, sizeof i));
	for (uint32_t k = 6; k <= 8; k++) {
		struct instance j = i;
		printf("wi: instance: %s: %s: too short: %s", name, op[k - 6], ctl(k, id, &j, sizeof j - 8));
		printf(", nothing given: %s, no interval: %s", ctl(k, id, NULL, sizeof j), ctl(k, 0, &j, sizeof j));
		j.id = 0; printf(", another interval: %s", ctl(k, id + 1000, &j, sizeof j));
		j.id = 5; printf(", and a number: %s", ctl(k, id + 1000, &j, sizeof j));
		j.id = 0; printf(", no number: %s\n", ctl(k, id, &j, sizeof j));
	}
	if (join == 1) work_interval_leave();
	work_interval_destroy(w);
	i.id = 5; printf("wi: instance: %s: given back, then start: %s, finish: %s\n", name, ctl(6, id, &i, sizeof i), ctl(8, id, &i, sizeof i));
}
static void *instances(void *a)
{
	switch ((size_t)a) {
	case 0: instance("CA_CLIENT (as AppKit)", T(3), 0); break;
	case 1: instance("DEFAULT, adopted", 7, 1); break;
	case 2: instance("DEFAULT, not adopted", 7, 0); break;
	case 3: instance("DEFAULT, left again", 7, 2); break;
	}
	return NULL;
}
static void *one(void *a)
{
	const size_t i = (size_t)a;
	work_interval_t w = NULL;
	errno = 0;
	int r = work_interval_create(&w, ask[i].flags);
	printf("wi: %s: %s: %s\n", me, ask[i].name, r == 0 ? "yes" : strerror(errno));
	if (r != 0) return NULL;
	if ((ask[i].flags >> 28) == 3) {
		uint64_t n = mach_absolute_time();
		errno = 0;
		r = work_interval_notify_simple(w, n, n + 400000, n + 400000);
		printf("wi: %s: %s: told of a frame: %s\n", me, ask[i].name, r == 0 ? "yes" : strerror(errno));
	}
	errno = 0;
	r = work_interval_destroy(w);
	printf("wi: %s: %s: given back: %s\n", me, ask[i].name, r == 0 ? "yes" : strerror(errno));
	return NULL;
}
int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc > 1) me = "an application";
	const int frames = argc > 2; /* a program has one CA_CLIENT interval in its life: the frames have their own */
	if (getuid() == 0 && (setgid(20) || setuid(501))) { perror("wi: setuid"); return 1; }
	/* an application asks for nothing but what AppKit does */
	for (size_t i = frames ? sizeof(ask) / sizeof(ask[0]) : argc > 1 ? sizeof(ask) / sizeof(ask[0]) - 2 : 0; i < sizeof(ask) / sizeof(ask[0]); i++) {
		pthread_t t;
		pthread_create(&t, NULL, one, (void *)i);
		pthread_join(t, NULL);
	}
	for (size_t i = 0; frames && i < 4; i++) {
		pthread_t t;
		pthread_create(&t, NULL, instances, (void *)i);
		pthread_join(t, NULL);
	}
	if (argc == 1) {
		for (int i = 0; i < 2; i++) {
			char *const av[] = { argv[0], (char *)"app", i ? (char *)"frames" : NULL, NULL };
			posix_spawnattr_t a; pid_t p; int st = -1;
			posix_spawnattr_init(&a);
			posix_spawnattr_setprocesstype_np(&a, APP_DEFAULT);
			int e = posix_spawn(&p, argv[0], NULL, &a, av, environ);
			if (e == 0) waitpid(p, &st, 0);
			printf("wi: the application%s: %s, %d\n", i ? ", its frames" : "", e ? strerror(e) : "ran", st);
		}
		printf("wi: end\n");
	}
	return 0;
}
