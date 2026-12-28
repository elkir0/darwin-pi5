/*
 * The system calls that macOS 27 has and the published kernel has not: pipe2, dup3, getumask,
 * fsctlat, guarded_ftruncate_np, aio_readv and aio_writev; and of fcntl(2) the close-on-fork mark,
 * with a guard and without, and F_RDADVISEV.
 *
 *   xcrun clang -arch arm64 -Wl,-undefined,dynamic_lookup -o new_syscalls_guest new_syscalls_guest.c
 *
 * Run it on a Mac and on the Pi, and compare: new_syscalls_guest.expected is the answer of a Mac
 * (macOS 27.0.1).  Only the lines that say "may differ" may differ: ours answers ENOTSUP to the
 * two aio calls.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <aio.h>
#include <signal.h>
#include <sys/wait.h>
#ifndef F_DUPFD_CLOFORK
#define F_DUPFD_CLOFORK 115
#endif
#ifndef F_RDADVISEV
#define F_RDADVISEV 116
struct radvisoryv { unsigned int rav_flags, rav_count; struct radvisory *rav_ranges; };
#endif
#ifndef O_CLOFORK
#define O_CLOFORK 0x08000000
#endif
#ifndef FD_CLOFORK
#define FD_CLOFORK 2
#endif
#define FSCTL_SYNC_VOLUME _IOW('A', 1, uint32_t)
#define FSCTL_SYNC_WAIT 2
extern int fsctl(const char *, unsigned long, void *, unsigned int);
typedef uint64_t guardid_t;
extern int pipe2(int[2], int);
extern int dup3(int, int, int);
extern mode_t getumask(void);
extern int fsctlat(int, const char *, unsigned long, void *, unsigned int);
extern int guarded_open_np(const char *, const guardid_t *, unsigned int, int, ...);
extern int guarded_close_np(int, const guardid_t *);
extern int guarded_ftruncate_np(int, const guardid_t *, off_t);
static const char *err(int r) { return r < 0 ? strerror(errno) : "yes"; }
static void flags(const char *n, int fd) { printf("sys7: %s: fd flags %d, %s\n", n, fcntl(fd, F_GETFD), fcntl(fd, F_GETFL) & O_NONBLOCK ? "nonblock" : "block"); }
static struct radvisory far_away[65];
static void advise(const char *what, int fd, unsigned int flags, unsigned int count, struct radvisory *ranges)
{
	struct radvisoryv a = { flags, count, ranges };
	int r = fcntl(fd, F_RDADVISEV, &a);
	printf("sys7: F_RDADVISEV, %s: %s\n", what, err(r));
}
/* the mark of close on fork: only the guard GUARD_CLOSE (1) keeps it; GUARD_DUP is 2 */
static void guarded_mark(const char *path, unsigned int guard)
{
	const guardid_t g = 0x1234;
	int fd = guarded_open_np(path, &g, guard, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
	printf("sys7: guard %u: opened with %d", guard, fcntl(fd, F_GETFD));
	const int marks[] = { FD_CLOEXEC, FD_CLOEXEC | FD_CLOFORK, FD_CLOEXEC };
	for (int i = 0; i < 3; i++) { int r = fcntl(fd, F_SETFD, marks[i]); printf(", F_SETFD %d: %s, %d", marks[i], err(r), fcntl(fd, F_GETFD)); }
	printf("\n"); guarded_close_np(fd, &g);
}
int main(void)
{
	int p[2], r; char c = 0;
	const int f[] = { 0, O_CLOEXEC, O_CLOFORK, O_NONBLOCK, O_CLOEXEC | O_CLOFORK | O_NONBLOCK };
	signal(SIGSYS, SIG_IGN); setvbuf(stdout, NULL, _IOLBF, 0);
	for (size_t i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
		r = pipe2(p, f[i]); printf("sys7: pipe2 %zu: %s\n", i, err(r)); if (r < 0) continue;
		flags("pipe2 read end", p[0]); flags("pipe2 write end", p[1]);
		printf("sys7: pipe2 carries a byte: %s\n", write(p[1], "x", 1) == 1 && read(p[0], &c, 1) == 1 && c == 'x' ? "yes" : "NO");
		close(p[0]); close(p[1]);
	}
	r = pipe2(p, O_APPEND); printf("sys7: pipe2 with a flag it does not know: %s\n", err(r));
	for (size_t i = 0; i < 3; i++) { r = dup3(1, 40, f[i]); printf("sys7: dup3 %zu: %s\n", i, r == 40 ? "yes" : err(r)); if (r >= 0) flags("dup3", 40); }
	r = dup3(1, 1, 0); printf("sys7: dup3 on itself: %s\n", err(r));
	r = dup3(99, 41, 0); printf("sys7: dup3 of a closed one: %s\n", err(r));
	r = dup3(1, 41, O_APPEND); printf("sys7: dup3 with a flag it does not know: %s\n", err(r));
	int z = open("/dev/null", O_RDONLY);
	for (int i = 0; i < 4; i++) { r = fcntl(z, F_SETFD, i ^ 2); printf("sys7: F_SETFD %d: %s, %d\n", i ^ 2, err(r), fcntl(z, F_GETFD)); }
	r = fcntl(z, F_DUPFD_CLOFORK, 50); printf("sys7: F_DUPFD_CLOFORK: %s\n", r == 50 ? "yes" : err(r)); flags("F_DUPFD_CLOFORK", 50);
	fcntl(z, F_SETFD, 0); fflush(stdout);
	pid_t k = fork(); if (k == 0) _exit((fcntl(z, F_GETFD) >= 0 ? 1 : 0) | (fcntl(50, F_GETFD) >= 0 ? 2 : 0));
	int gone = 0; waitpid(k, &gone, 0); printf("sys7: a child has the plain one %s, the close-on-fork one %s\n", WEXITSTATUS(gone) & 1 ? "yes" : "no", WEXITSTATUS(gone) & 2 ? "yes" : "no");
	umask(027); printf("sys7: getumask: %o, umask after it: %o\n", getumask(), umask(022));
	char d[] = "/tmp/sys7.XXXXXX"; if (!mkdtemp(d)) { perror("sys7"); return 1; }
	int dir = open(d, O_RDONLY | O_DIRECTORY); char path[64]; snprintf(path, sizeof path, "%s/f", d);
	const guardid_t g = 0x1234, bad = 0x4321;
	int fd = guarded_open_np(path, &g, 1 | 2, O_CREAT | O_RDWR | O_CLOEXEC, 0644); printf("sys7: guarded_open_np: %s\n", err(fd));
	struct stat st;
	r = guarded_ftruncate_np(fd, &g, 12345); fstat(fd, &st); printf("sys7: guarded_ftruncate_np: %s, %lld bytes\n", err(r), (long long)st.st_size);
	r = guarded_ftruncate_np(fd, &bad, 1); fstat(fd, &st); printf("sys7: guarded_ftruncate_np, wrong guard: %s, %lld bytes\n", err(r), (long long)st.st_size);
	r = guarded_ftruncate_np(fd, &g, -1); printf("sys7: guarded_ftruncate_np, minus one: %s\n", err(r));
	uint32_t w = FSCTL_SYNC_WAIT;
	r = fsctl(path, FSCTL_SYNC_VOLUME, &w, 0); printf("sys7: fsctl sync: %s\n", err(r));
	r = fsctlat(dir, "f", FSCTL_SYNC_VOLUME, &w, 0); printf("sys7: fsctlat sync: %s\n", err(r));
	r = fsctlat(dir, "none", FSCTL_SYNC_VOLUME, &w, 0); printf("sys7: fsctlat, no such file: %s\n", err(r));
	r = fsctlat(99, "f", FSCTL_SYNC_VOLUME, &w, 0); printf("sys7: fsctlat, closed folder: %s\n", err(r));
	r = fsctlat(AT_FDCWD, path, FSCTL_SYNC_VOLUME, &w, 0); printf("sys7: fsctlat, whole path: %s\n", err(r));
	guarded_close_np(fd, &g); guarded_mark(path, 1 | 2); guarded_mark(path, 2);
	fd = open(path, O_RDWR); r = ftruncate(fd, 65 * 16384);
	for (int i = 0; i < 65; i++) far_away[i] = (struct radvisory){ i * 16384, 16384 };
	advise("one range", fd, 0, 1, far_away); advise("64", fd, 0, 64, far_away); advise("65", fd, 0, 65, far_away); advise("none", fd, 0, 0, far_away);
	advise("no array", fd, 0, 2, NULL); advise("a flag it does not know", fd, 2, 2, far_away); advise("no age, without the entitlement", fd, 1, 2, far_away);
	far_away[1].ra_offset = -1; advise("a range before the start", fd, 0, 3, far_away); far_away[1] = (struct radvisory){ 0, -5 }; advise("a negative length", fd, 0, 3, far_away);
	far_away[1] = (struct radvisory){ 1 << 30, 5 }; advise("a range beyond the end", fd, 0, 3, far_away); r = fcntl(fd, F_RDADVISE, &far_away[1]); printf("sys7: F_RDADVISE, the same range: %s\n", err(r));
	if (pipe(p) == 0) advise("a pipe", p[0], 0, 1, far_away); advise("a folder", dir, 0, 1, far_away); advise("a closed one", 99, 0, 1, far_away);
	r = fcntl(fd, F_RDADVISEV, NULL); printf("sys7: F_RDADVISEV without an argument: %s\n", err(r));
	close(fd); unlink(path); rmdir(d);
	struct aiocb a; memset(&a, 0, sizeof a); a.aio_fildes = -1;
	r = syscall(246, &a); printf("sys7: aio_readv on a closed one (may differ): %s\n", err(r));
	r = syscall(247, &a); printf("sys7: aio_writev on a closed one (may differ): %s\n", err(r));
	printf("sys7: end\n"); return 0;
}
