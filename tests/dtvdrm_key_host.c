/*
 * dtvdrm_key_host.c: host tests of the key tools/gpu/dtvdrm/dtvdrm.c gives each connection
 * (alloc_key_fd(), own_file_fd()): the read end of a pipe() when a Sandbox allows it, else the
 * library's own file or a folder above it -- a key a connection already has is passed over --
 * else /dev/null. dtvdrm.c is compiled with -Dpipe=test_pipe -Dopen=test_open; this source is
 * compiled without them and provides test_pipe() and test_open(), each told to answer through
 * the real call or to fail with EPERM (test_open() by path); both count their calls and record
 * the paths and flags.
 *
 * Prints one line per check and "N checks, F failed" on the last line. With the argument
 * "threads" it runs only the eight-thread open/close rounds (tests/test_dtvdrm.py builds the
 * same source once more with ThreadSanitizer for them). With "--exec-probe" it only answers
 * whether a descriptor survived an exec, for the check that a key closes on exec.
 *
 * SPDX-License-Identifier: MIT
 */

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/error.h>
#include <mach/kern_return.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "drm.h"
#include "dtv_v3d_abi.h"
#include "dtvdrm.h"
#include "v3d_drm.h"
#include "xf86drm.h"

#define FAKE_SUCCESS KERN_SUCCESS
#define FAKE_BAD_ARGUMENT (err_system(0x38) | err_sub(0) | 0x2c2)

/* The value the fake kernel answers into struct drm_v3d_get_param.value. */
#define FAKE_PARAM_BASE 0x5a000000ULL

/* dtvdrm.c's DTVDRM_MAX_CONNS: how many connections can be live at once. */
#define MAX_CONNS 16

/* How many candidate paths (the program's file, then each folder above) are tracked. */
#define MAX_CAND 64

#define RECORDED_MAX 512

#define THREADS 8
#define ROUNDS 200

static int g_checks;
static int g_failed;

static void check(bool cond, const char *desc)
{
	g_checks++;
	if (cond) {
		printf("PASS: %s\n", desc);
	} else {
		g_failed++;
		printf("FAIL: %s\n", desc);
	}
}

/* --- test_pipe() and test_open(): what dtvdrm.c's pipe() and open() become --- */

static pthread_mutex_t g_rec_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_pipe_calls;
static int g_pipe_fail; /* != 0: test_pipe() fails with EPERM */

static int g_open_calls;   /* every test_open() call */
static int g_open_refused; /* the calls answered EPERM */
static size_t g_open_count;
static char g_open_path[RECORDED_MAX][PATH_MAX];
static int g_open_flags[RECORDED_MAX];
static int g_open_failed[RECORDED_MAX];

/* Refusal by path: the first rule that names the path wins, else the default. */
static int g_open_default_fail;
static struct {
	char path[PATH_MAX];
	int fail;
} g_open_rules[MAX_CAND];
static size_t g_open_rule_count;

static void recording_reset(void)
{
	pthread_mutex_lock(&g_rec_lock);
	g_pipe_calls = 0;
	g_pipe_fail = 0;
	g_open_calls = 0;
	g_open_refused = 0;
	g_open_count = 0;
	g_open_default_fail = 0;
	g_open_rule_count = 0;
	pthread_mutex_unlock(&g_rec_lock);
}

static void pipe_fails(int fail)
{
	pthread_mutex_lock(&g_rec_lock);
	g_pipe_fail = fail;
	pthread_mutex_unlock(&g_rec_lock);
}

static void open_rule(const char *path, int fail)
{
	pthread_mutex_lock(&g_rec_lock);
	if (g_open_rule_count < MAX_CAND) {
		strlcpy(g_open_rules[g_open_rule_count].path, path, PATH_MAX);
		g_open_rules[g_open_rule_count].fail = fail;
		g_open_rule_count++;
	}
	pthread_mutex_unlock(&g_rec_lock);
}

static void open_refuse_all(void)
{
	pthread_mutex_lock(&g_rec_lock);
	g_open_default_fail = 1;
	g_open_rule_count = 0;
	pthread_mutex_unlock(&g_rec_lock);
}

static void open_refuse_all_but(const char *path)
{
	pthread_mutex_lock(&g_rec_lock);
	g_open_default_fail = 1;
	g_open_rule_count = 0;
	pthread_mutex_unlock(&g_rec_lock);
	open_rule(path, 0);
}

int test_pipe(int pfd[2])
{
	int fail;

	pthread_mutex_lock(&g_rec_lock);
	g_pipe_calls++;
	fail = g_pipe_fail;
	pthread_mutex_unlock(&g_rec_lock);
	if (fail) {
		errno = EPERM;
		return -1;
	}
	return pipe(pfd);
}

int test_open(const char *path, int flags, ...)
{
	int fail;

	if (path == NULL) {
		errno = EFAULT;
		return -1;
	}
	pthread_mutex_lock(&g_rec_lock);
	g_open_calls++;
	fail = g_open_default_fail;
	for (size_t i = 0; i < g_open_rule_count; i++) {
		if (strcmp(g_open_rules[i].path, path) == 0) {
			fail = g_open_rules[i].fail;
			break;
		}
	}
	if (g_open_count < RECORDED_MAX) {
		size_t slot = g_open_count++;

		strlcpy(g_open_path[slot], path, sizeof(g_open_path[slot]));
		g_open_flags[slot] = flags;
		g_open_failed[slot] = fail;
	}
	if (fail)
		g_open_refused++;
	pthread_mutex_unlock(&g_rec_lock);

	if (fail) {
		errno = EPERM;
		return -1;
	}
	if ((flags & O_CREAT) != 0) {
		va_list ap;
		int mode;

		va_start(ap, flags);
		mode = va_arg(ap, int);
		va_end(ap);
		return open(path, flags, (mode_t)mode);
	}
	return open(path, flags);
}

/* --- The fake kernel: every connection its own io_conn, GET_PARAM answered --- */

static struct {
	pthread_mutex_t lock;
	int open_calls;
	int close_calls;
	int method_calls;
	uint32_t next_conn;
	uint32_t last_opened_conn;
	uint32_t last_closed_conn;
	uint32_t last_conn;
	uint32_t last_selector;
} g_fake = {.lock = PTHREAD_MUTEX_INITIALIZER};

static int32_t fake_service_open(const char *service_class, uint32_t connect_type,
				 uint32_t *conn_out)
{
	(void)service_class;
	(void)connect_type;
	pthread_mutex_lock(&g_fake.lock);
	g_fake.open_calls++;
	*conn_out = ++g_fake.next_conn;
	g_fake.last_opened_conn = *conn_out;
	pthread_mutex_unlock(&g_fake.lock);
	return FAKE_SUCCESS;
}

static int32_t fake_service_close(uint32_t conn)
{
	pthread_mutex_lock(&g_fake.lock);
	g_fake.close_calls++;
	g_fake.last_closed_conn = conn;
	pthread_mutex_unlock(&g_fake.lock);
	return FAKE_SUCCESS;
}

static int32_t fake_call_method(uint32_t conn, uint32_t selector, const uint64_t *input,
				uint32_t input_cnt, const void *input_struct,
				size_t input_struct_cnt, uint64_t *output, uint32_t *output_cnt,
				void *output_struct, size_t *output_struct_cnt)
{
	int32_t kr = FAKE_SUCCESS;

	(void)input;
	(void)input_cnt;
	(void)output;
	(void)output_cnt;
	pthread_mutex_lock(&g_fake.lock);
	g_fake.method_calls++;
	g_fake.last_conn = conn;
	g_fake.last_selector = selector;
	switch (selector) {
	case DTV_V3D_SEL_WAIT_SEQ:
		/* the probe of the job queue at dtvdrm_open() */
		break;
	case DTV_V3D_SEL_GET_PARAM: {
		struct drm_v3d_get_param p;

		if (input_struct == NULL || input_struct_cnt != sizeof(p) ||
		    output_struct == NULL || output_struct_cnt == NULL ||
		    *output_struct_cnt < sizeof(p)) {
			kr = FAKE_BAD_ARGUMENT;
			break;
		}
		memcpy(&p, input_struct, sizeof(p));
		p.value = FAKE_PARAM_BASE | p.param;
		memcpy(output_struct, &p, sizeof(p));
		*output_struct_cnt = sizeof(p);
		break;
	}
	default:
		kr = FAKE_BAD_ARGUMENT;
		break;
	}
	pthread_mutex_unlock(&g_fake.lock);
	return kr;
}

static const struct dtvdrm_kernel_ops g_fake_ops = {
    .service_open = fake_service_open,
    .service_close = fake_service_close,
    .call_method = fake_call_method,
};

/* --- Helpers --- */

static dev_t g_null_dev;
static ino_t g_null_ino;

/* An address of this binary, for dladdr() as dtvdrm.c's own_file_fd() does it. */
static const char g_anchor;

/*
 * The paths own_file_fd() tries, in order: the program's own file (dladdr() of this binary,
 * the same image dtvdrm.c's dladdr() names), then each folder above, up to the last one whose
 * parent would be the root. Returns how many there are; at most cap are written out.
 */
static size_t own_candidates(char paths[][PATH_MAX], size_t cap)
{
	Dl_info info;
	char path[PATH_MAX];
	size_t n = 0;

	if (dladdr(&g_anchor, &info) == 0 || info.dli_fname == NULL)
		return 0;
	if (strlcpy(path, info.dli_fname, sizeof(path)) >= sizeof(path))
		return 0;
	for (;;) {
		char *slash;

		if (n < cap)
			strlcpy(paths[n], path, PATH_MAX);
		n++;
		slash = strrchr(path, '/');
		if (slash == NULL || slash == path)
			break;
		*slash = '\0';
	}
	return n;
}

static bool key_of(int fd, dev_t *dev, ino_t *ino)
{
	struct stat st;

	if (fstat(fd, &st) != 0)
		return false;
	*dev = st.st_dev;
	*ino = st.st_ino;
	return true;
}

/* The fd's file is the path's file (same st_dev, st_ino). */
static bool fd_is_path(int fd, const char *path)
{
	struct stat a, b;

	if (fstat(fd, &a) != 0 || stat(path, &b) != 0)
		return false;
	return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

static int count_open_fds(void)
{
	int n = 0;

	for (int fd = 0; fd <= 255; fd++)
		if (fcntl(fd, F_GETFD) >= 0)
			n++;
	return n;
}

/* One GET_PARAM through fd; 0 and the io_conn the fake kernel saw, or -1. */
static int get_param_conn(int fd, uint32_t *conn_out)
{
	struct drm_v3d_get_param gp = {
	    .param = DRM_V3D_PARAM_V3D_CORE0_IDENT0,
	    .pad = 0,
	    .value = 0,
	};

	if (drmIoctl(fd, DRM_IOCTL_V3D_GET_PARAM, &gp) != 0)
		return -1;
	if (gp.value != (FAKE_PARAM_BASE | DRM_V3D_PARAM_V3D_CORE0_IDENT0))
		return -1;
	if (g_fake.last_selector != DTV_V3D_SEL_GET_PARAM)
		return -1;
	*conn_out = g_fake.last_conn;
	return 0;
}

/* --- The check that a key closes on exec: fork, exec this binary, ask it --- */

static int exec_probe(int argc, char **argv)
{
	struct stat st;
	dev_t dev;
	ino_t ino;
	int fd;

	if (argc < 5)
		return 2;
	fd = atoi(argv[2]);
	dev = (dev_t)strtoull(argv[3], NULL, 10);
	ino = (ino_t)strtoull(argv[4], NULL, 10);
	if (fstat(fd, &st) != 0)
		return 0; /* closed: the descriptor did not survive the exec */
	if (st.st_dev == dev && st.st_ino == ino)
		return 1; /* the very file is still there: it survived */
	return 0;	  /* the number was reused by another file: the key is gone */
}

static bool key_closes_on_exec(int fd, dev_t dev, ino_t ino)
{
	Dl_info info;
	char self[PATH_MAX];
	char fd_str[16], dev_str[32], ino_str[32];
	pid_t pid;
	int status;

	if (dladdr(&g_anchor, &info) == 0 || info.dli_fname == NULL)
		return false;
	if (strlcpy(self, info.dli_fname, sizeof(self)) >= sizeof(self))
		return false;
	if (strchr(self, '/') == NULL) {
		/* execl() does not search PATH: make the name relative to the cwd. */
		memmove(self + 2, self, strlen(self) + 1);
		self[0] = '.';
		self[1] = '/';
	}
	snprintf(fd_str, sizeof(fd_str), "%d", fd);
	snprintf(dev_str, sizeof(dev_str), "%llu", (unsigned long long)dev);
	snprintf(ino_str, sizeof(ino_str), "%llu", (unsigned long long)ino);
	pid = fork();
	if (pid < 0)
		return false;
	if (pid == 0) {
		execl(self, self, "--exec-probe", fd_str, dev_str, ino_str, (char *)NULL);
		_exit(127);
	}
	if (waitpid(pid, &status, 0) < 0)
		return false;
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* --- 8. Eight threads open and close connections, the pipe refused --- */

static struct {
	pthread_mutex_t lock;
	bool live[THREADS];
	dev_t dev[THREADS];
	ino_t ino[THREADS];
} g_live = {.lock = PTHREAD_MUTEX_INITIALIZER};

/* macOS has no pthread_barrier_t: all THREADS threads wait here together. */
static pthread_mutex_t g_bar_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_bar_cond = PTHREAD_COND_INITIALIZER;
static int g_bar_arrived;
static unsigned g_bar_generation;

static void barrier_wait(void)
{
	pthread_mutex_lock(&g_bar_lock);
	unsigned gen = g_bar_generation;

	if (++g_bar_arrived == THREADS) {
		g_bar_arrived = 0;
		g_bar_generation++;
		pthread_cond_broadcast(&g_bar_cond);
	} else {
		while (gen == g_bar_generation)
			pthread_cond_wait(&g_bar_cond, &g_bar_lock);
	}
	pthread_mutex_unlock(&g_bar_lock);
}

struct thread_arg {
	int idx;
	int open_failed;
	int close_failed;
	int dup_keys;
};

static void *key_thread(void *arg)
{
	struct thread_arg *ta = arg;
	int idx = ta->idx;

	for (int i = 0; i < ROUNDS; i++) {
		struct stat st;
		int fd = dtvdrm_open();
		bool published = false;

		if (fd < 0) {
			ta->open_failed++;
		} else if (fstat(fd, &st) != 0) {
			ta->open_failed++;
		} else if (st.st_dev != g_null_dev || st.st_ino != g_null_ino) {
			pthread_mutex_lock(&g_live.lock);
			g_live.live[idx] = true;
			g_live.dev[idx] = st.st_dev;
			g_live.ino[idx] = st.st_ino;
			pthread_mutex_unlock(&g_live.lock);
			published = true;
		}
		/*
		 * All eight connections are live at once here, so four folders and four
		 * /dev/null keys are out together every round. A key is unpublished before
		 * dtvdrm_close(): a key freed and legitimately taken again is never seen
		 * twice, because the taker's own_file_fd() could only pass the taken-key
		 * search after the close that follows the unpublishing.
		 */
		barrier_wait();
		if (published) {
			for (int k = 0; k < 16; k++) {
				if (k > 0)
					sched_yield();
				pthread_mutex_lock(&g_live.lock);
				for (int j = 0; j < THREADS; j++)
					if (j != idx && g_live.live[j] &&
					    g_live.dev[j] == st.st_dev &&
					    g_live.ino[j] == st.st_ino)
						ta->dup_keys++;
				pthread_mutex_unlock(&g_live.lock);
			}
			pthread_mutex_lock(&g_live.lock);
			g_live.live[idx] = false;
			pthread_mutex_unlock(&g_live.lock);
		}
		if (fd >= 0 && dtvdrm_close(fd) != 0)
			ta->close_failed++;
	}
	return NULL;
}

static int run_threads(size_t ncand, char cand[][PATH_MAX])
{
	pthread_t t[THREADS];
	struct thread_arg args[THREADS];
	size_t refuse = ncand > 4 ? ncand - 4 : 0;
	int dup = 0, open_failed = 0, close_failed = 0;

	/*
	 * The pipe refused, and all but four of the candidate paths refused too, so that
	 * the eight connections live at once cannot all find a folder of their own: four
	 * keys are folders, which must never repeat, and four are /dev/null, which
	 * several connections may share.
	 */
	recording_reset();
	pipe_fails(1);
	for (size_t i = 0; i < refuse; i++)
		open_rule(cand[i], 1);
	pthread_mutex_lock(&g_live.lock);
	for (int i = 0; i < THREADS; i++)
		g_live.live[i] = false;
	pthread_mutex_unlock(&g_live.lock);

	for (intptr_t i = 0; i < THREADS; i++) {
		args[i] = (struct thread_arg){.idx = (int)i};
		if (pthread_create(&t[i], NULL, key_thread, &args[i]) != 0) {
			printf("FAIL: pthread_create\n");
			fflush(stdout);
			_exit(1); /* the threads already created would wait at the barrier */
		}
	}
	for (int i = 0; i < THREADS; i++) {
		pthread_join(t[i], NULL);
		dup += args[i].dup_keys;
		open_failed += args[i].open_failed;
		close_failed += args[i].close_failed;
	}
	printf("threads: %d duplicate keys, %d open failed, %d close failed\n", dup, open_failed,
	       close_failed);
	printf("threads: %d wrong\n", dup + open_failed + close_failed);
	return dup + open_failed + close_failed;
}

int main(int argc, char **argv)
{
	static char cand[MAX_CAND][PATH_MAX];
	size_t ncand;
	struct stat st;

	if (argc > 1 && strcmp(argv[1], "--exec-probe") == 0) {
		int rc = exec_probe(argc, argv);

		_exit(rc);
	}
	if (stat("/dev/null", &st) != 0) {
		printf("FAIL: cannot stat /dev/null\n");
		return 1;
	}
	g_null_dev = st.st_dev;
	g_null_ino = st.st_ino;
	ncand = own_candidates(cand, MAX_CAND);
	if (ncand > MAX_CAND)
		ncand = MAX_CAND; /* only the first MAX_CAND paths are recorded */
	dtvdrm_set_kernel_ops(&g_fake_ops);

	if (argc > 1 && strcmp(argv[1], "threads") == 0)
		return run_threads(ncand, cand) != 0;

	{
		char desc[160];

		snprintf(desc, sizeof(desc),
			 "the program's path leaves %zu candidate keys (need 3..%d)", ncand,
			 MAX_CONNS - 2);
		check(ncand >= 3 && ncand <= MAX_CONNS - 2, desc);
	}
	if (ncand < 3 || ncand > MAX_CONNS - 2) {
		printf("%d checks, %d failed\n", g_checks, g_failed);
		return 1;
	}

	/* 1. pipe() allowed: the key is a pipe, and no file of the library is opened. */
	recording_reset();
	{
		int fd = dtvdrm_open();
		struct stat kst;

		check(fd >= 0, "pipe allowed: dtvdrm_open succeeds");
		check(g_pipe_calls == 1, "pipe allowed: pipe() is tried once");
		check(g_open_calls == 0, "pipe allowed: no file of the library is opened");
		check(fd >= 0 && fstat(fd, &kst) == 0 && S_ISFIFO(kst.st_mode),
		      "pipe allowed: the key is a pipe");
		check(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0,
		      "pipe allowed: the key closes on exec");
		check(fd >= 0 && dtvdrm_close(fd) == 0, "pipe allowed: the connection closes");
	}

	/* 2. pipe() refused: the key is the program's own file, O_RDONLY|O_CLOEXEC, and it
	 * closes on exec. */
	recording_reset();
	pipe_fails(1);
	{
		int fd = dtvdrm_open();
		dev_t dev = 0;
		ino_t ino = 0;

		check(fd >= 0, "pipe refused: dtvdrm_open succeeds on the program's own file");
		check(g_pipe_calls == 1 && g_open_calls == 1,
		      "pipe refused: pipe() once, then one open");
		check(g_open_count == 1 && strcmp(g_open_path[0], cand[0]) == 0 &&
			  (g_open_flags[0] & O_ACCMODE) == O_RDONLY &&
			  (g_open_flags[0] & O_CLOEXEC) == O_CLOEXEC && !g_open_failed[0],
		      "pipe refused: the program's own file is opened O_RDONLY|O_CLOEXEC");
		check(fd >= 0 && key_of(fd, &dev, &ino) && fd_is_path(fd, cand[0]),
		      "pipe refused: the key is the program's own file (st_dev/st_ino)");
		check(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0,
		      "pipe refused: the key has FD_CLOEXEC");
		check(fd >= 0 && key_closes_on_exec(fd, dev, ino),
		      "pipe refused: the key closes on exec");
		check(fd >= 0 && dtvdrm_close(fd) == 0, "pipe refused: the connection closes");
	}

	/* 3. pipe() refused, three connections without closing the first: three different
	 * keys, each a folder above the last; a GET_PARAM through each fd, and through a
	 * duplicate of it, reaches its own connection of the fake kernel. */
	recording_reset();
	pipe_fails(1);
	{
		int fds[3] = {-1, -1, -1};
		uint32_t conns[3] = {0, 0, 0};
		dev_t devs[3] = {0, 0, 0};
		ino_t inos[3] = {0, 0, 0};
		static const char *where[3] = {
		    "the program's own file",
		    "the folder above it",
		    "the folder above that",
		};
		bool opened = true;

		for (int i = 0; i < 3; i++) {
			int before = g_open_calls;
			char desc[160];
			struct stat kst;
			int tried;

			fds[i] = dtvdrm_open();
			if (fds[i] < 0) {
				opened = false;
				continue;
			}
			conns[i] = g_fake.last_opened_conn;
			tried = g_open_calls - before;
			snprintf(desc, sizeof(desc),
				 "pipe refused: connection %d tries %d paths and stops", i + 1,
				 i + 1);
			check(tried == i + 1, desc);
			snprintf(desc, sizeof(desc), "pipe refused: key %d is %s", i + 1, where[i]);
			check(fd_is_path(fds[i], cand[i]), desc);
			snprintf(desc, sizeof(desc), "pipe refused: key %d is a %s", i + 1,
				 i == 0 ? "regular file" : "folder");
			check(fstat(fds[i], &kst) == 0 &&
				  (i == 0 ? S_ISREG(kst.st_mode) : S_ISDIR(kst.st_mode)),
			      desc);
			check(key_of(fds[i], &devs[i], &inos[i]), "pipe refused: key is stat-able");
		}
		check(opened, "pipe refused: three connections open without closing the first");
		check(opened && ((devs[0] != devs[1] || inos[0] != inos[1]) &&
				 (devs[1] != devs[2] || inos[1] != inos[2]) &&
				 (devs[0] != devs[2] || inos[0] != inos[2])),
		      "pipe refused: the three keys are different");
		for (int i = 0; i < 3; i++) {
			uint32_t seen = 0;
			char desc[160];

			snprintf(desc, sizeof(desc),
				 "GET_PARAM through key %d reaches its own connection", i + 1);
			check(fds[i] >= 0 && get_param_conn(fds[i], &seen) == 0 && seen == conns[i],
			      desc);
		}
		for (int i = 0; i < 3; i++) {
			int dup = fds[i] >= 0 ? fcntl(fds[i], F_DUPFD_CLOEXEC, 0) : -1;
			uint32_t seen = 0;
			char desc[160];
			bool ok;

			ok = dup >= 0 && get_param_conn(dup, &seen) == 0 && seen == conns[i];
			snprintf(
			    desc, sizeof(desc),
			    "GET_PARAM through a duplicate of key %d reaches its own connection",
			    i + 1);
			check(ok, desc);
			if (dup >= 0) {
				dtvdrm_forget_fd(dup);
				close(dup);
			}
		}

		/* 4. The first connection closed: its key is free again, and the next
		 * connection takes it. */
		if (fds[0] >= 0)
			check(dtvdrm_close(fds[0]) == 0, "the first connection closes");
		{
			int fd = dtvdrm_open();

			check(fd >= 0 && fd_is_path(fd, cand[0]),
			      "the freed key is taken again by the next connection");
			if (fd >= 0)
				dtvdrm_close(fd);
		}
		for (int i = 1; i < 3; i++)
			if (fds[i] >= 0)
				dtvdrm_close(fds[i]);
	}

	/* 5. pipe() refused and the first candidate refused by test_open(): the next folder
	 * up is taken; no descriptor leaked. */
	recording_reset();
	pipe_fails(1);
	open_rule(cand[0], 1);
	{
		int before = count_open_fds();
		int fd = dtvdrm_open();
		int after = count_open_fds();

		check(fd >= 0, "first candidate refused: dtvdrm_open succeeds one folder up");
		check(fd >= 0 && fd_is_path(fd, cand[1]),
		      "first candidate refused: the key is the next folder up");
		check(g_open_calls == 2 && g_open_refused == 1 && g_open_count == 2 &&
			  strcmp(g_open_path[0], cand[0]) == 0 && g_open_failed[0] &&
			  strcmp(g_open_path[1], cand[1]) == 0 && !g_open_failed[1],
		      "first candidate refused: the own file is refused, the folder above opened");
		check(after == before + 1,
		      "first candidate refused: one descriptor more, the key itself");
		check(fd >= 0 && dtvdrm_close(fd) == 0,
		      "first candidate refused: the connection closes");
		check(count_open_fds() == before, "first candidate refused: no descriptor leaked");
	}

	/* 6. pipe() refused and every path refused but /dev/null: the key is /dev/null, as
	 * before. Everything refused: -1, errno set, the kernel's connection closed again,
	 * nothing leaked. */
	recording_reset();
	pipe_fails(1);
	open_refuse_all_but("/dev/null");
	{
		int fd = dtvdrm_open();
		bool walked = g_open_count == ncand + 1;

		for (size_t i = 0; walked && i < ncand; i++)
			walked = strcmp(g_open_path[i], cand[i]) == 0 && g_open_failed[i];
		check(fd >= 0, "all paths but /dev/null refused: dtvdrm_open succeeds");
		check(fd >= 0 && fd_is_path(fd, "/dev/null"),
		      "all paths but /dev/null refused: the key is /dev/null");
		check(walked && strcmp(g_open_path[ncand], "/dev/null") == 0 &&
			  !g_open_failed[ncand] && g_open_refused == (int)ncand,
		      "all paths but /dev/null refused: every candidate tried, /dev/null last");
		if (fd >= 0)
			dtvdrm_close(fd);
	}
	recording_reset();
	pipe_fails(1);
	open_refuse_all();
	{
		int before = count_open_fds();
		int open_before = g_fake.open_calls;
		int close_before = g_fake.close_calls;
		uint32_t opened;
		int saved_errno;
		int fd;

		errno = 0;
		fd = dtvdrm_open();
		saved_errno = errno;
		opened = g_fake.last_opened_conn;
		check(fd == -1, "everything refused: dtvdrm_open fails");
		check(saved_errno != 0, "everything refused: errno is set");
		check(g_fake.open_calls == open_before + 1,
		      "everything refused: the kernel's connection was opened");
		check(g_fake.close_calls == close_before + 1 && g_fake.last_closed_conn == opened,
		      "everything refused: the kernel's connection is closed again");
		check(g_open_refused == (int)ncand + 1,
		      "everything refused: every candidate and /dev/null are refused");
		check(count_open_fds() == before, "everything refused: no descriptor leaked");
	}

	/* 7. More connections than there are folders above the program: the search ends (no
	 * endless loop) and the library falls back to /dev/null. */
	recording_reset();
	pipe_fails(1);
	{
		int want = (int)ncand + 2;
		int fds[MAX_CONNS];
		int n = 0;
		bool opened = true;
		bool fell_back = true;

		for (int i = 0; i < want; i++) {
			int before = g_open_calls;
			int tried;
			char desc[160];

			fds[i] = dtvdrm_open();
			if (fds[i] < 0) {
				opened = false;
				break;
			}
			n++;
			tried = g_open_calls - before;
			snprintf(desc, sizeof(desc), "connection %d tries %d paths and stops",
				 i + 1, i < (int)ncand ? i + 1 : (int)ncand + 1);
			check(tried == (i < (int)ncand ? i + 1 : (int)ncand + 1), desc);
		}
		check(opened && n == want,
		      "more connections than folders: all open, the search ends");
		for (int i = 0; i < n; i++) {
			char desc[160];
			bool ok;

			if (i < (int)ncand) {
				snprintf(desc, sizeof(desc), "connection %d keeps candidate %d",
					 i + 1, i + 1);
				ok = fd_is_path(fds[i], cand[i]);
			} else {
				snprintf(desc, sizeof(desc),
					 "connection %d falls back to /dev/null", i + 1);
				ok = fd_is_path(fds[i], "/dev/null");
				if (!ok)
					fell_back = false;
			}
			check(ok, desc);
		}
		check(
		    n > (int)ncand && fell_back,
		    "more connections than folders: the extra connections fall back to /dev/null");
		for (int i = 0; i < n; i++)
			dtvdrm_close(fds[i]);
	}

	/* 8. Eight threads open and close connections 200 times each, the pipe refused. */
	{
		int wrong = run_threads(ncand, cand);

		check(wrong == 0,
		      "eight threads: no two live connections share a key, no open or close fails");
	}

	printf("%d checks, %d failed\n", g_checks, g_failed);
	return g_failed == 0 ? 0 : 1;
}
