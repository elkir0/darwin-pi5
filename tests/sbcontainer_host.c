/*
 * Host harness and fakes for the block dtv_sb_container_set() / dtv_sb_container_get()
 * of bsd/kern/amfi_static.c: the Sandbox stand-in remembers the container path a process
 * gives for itself with its profile (Sandbox call 0, SYSCALL_SET_USERLAND_PROFILE) and
 * answers the get of a container path (call 4), the call PlugInKit makes when an extension
 * answers its host's first message.
 * tests/test_sbcontainer.py cuts the block out of the working tree's
 * third_party/xnu/bsd/kern/amfi_static.c (from the TUNABLE line to the closing brace of
 * dtv_sb_container_get) and writes it next to the stand-in header
 * dtv_sbcontainer_standins.h, included here before the block; the test builds the whole
 * under the sanitizers.  One line per check, last "N checks, F failed".
 *
 * The set is void and records for the caller itself, so the harness judges it by the table,
 * not by a return value.  The fakes assert the lock's discipline: every copy of the user's
 * memory (copyin, copyinstr, copyout) must happen OUTSIDE the mutex; every question about
 * a process must happen INSIDE it, except the set's reading of its own caller's pid and
 * version, which that code does before taking the lock.
 * SPDX-License-Identifier: MIT
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dtv_sbcontainer_standins.h>
#include <sbcontainer_block.h>
#undef printf

/* The lock, as the fakes see it: a depth, and two violation counters. */
static int lock_held;
static unsigned locks_taken, locks_released;
static unsigned copies_under_lock;  /* a copy of the user's memory while held: never */
static unsigned procs_outside_lock; /* a question about a process while not held: never */

/* The caller of the block call in flight, and whether it is a set: the set reads its own
 * caller's pid and version before taking the lock, and that is allowed. */
static proc_t current_caller;
static bool in_set_call;

void lck_mtx_lock(lck_mtx_t *lck)
{
	(void)lck;
	lock_held++;
	locks_taken++;
}

void lck_mtx_unlock(lck_mtx_t *lck)
{
	(void)lck;
	lock_held--;
	locks_released++;
}

/* The fakes keep the Mac's semantics: the copies answer EFAULT for address 0 and for the
 * addresses the test uses as unreadable, and copyinstr answers ENAMETOOLONG when too long. */
static uint64_t refused_cell; /* a cell the copies refuse, so that copyout fails on it */
static char marked[32];       /* a readable address the test uses as unreadable */

static bool is_bad(user_addr_t address)
{
	return address == 0 || address == (user_addr_t)(uintptr_t)marked ||
	    address == (user_addr_t)(uintptr_t)&refused_cell;
}

int copyin(user_addr_t from, void *to, size_t size)
{
	if (lock_held > 0)
		copies_under_lock++;
	if (is_bad(from))
		return EFAULT;
	memcpy(to, (const void *)(uintptr_t)from, size);
	return 0;
}

int copyout(const void *from, user_addr_t to, size_t size)
{
	if (lock_held > 0)
		copies_under_lock++;
	if (is_bad(to))
		return EFAULT;
	memcpy((void *)(uintptr_t)to, from, size);
	return 0;
}

int copyinstr(user_addr_t from, char *to, size_t size, size_t *done)
{
	size_t n = 0;
	int error;

	if (lock_held > 0)
		copies_under_lock++;
	error = is_bad(from) ? EFAULT : 0;
	if (!error) {
		const char *s = (const char *)(uintptr_t)from;
		while (n < size && s[n] != '\0') /* at most size bytes read, as the kernel's does */
			n++;
		if (n == size) /* no NUL in the first size bytes: the string does not fit */
			error = ENAMETOOLONG;
		else {
			memcpy(to, s, n + 1);
			n++; /* done counts the NUL too, as the kernel's does */
		}
	}
	if (done != NULL)
		*done = n;
	return error;
}

/* The processes the block asks about: a pid, its version, its uid, and whether it lives.
 * The named ones sit at fixed indices; the fill ones (256) follow. */
struct dtv_host_cred {
	uid_t uid;
};

struct proc {
	pid_t pid;
	uint32_t version;
	struct dtv_host_cred cred;
	bool alive;
};

enum {
	MAUI_PID = 100,     /* the extension that gives its container */
	CALLER_PID = 200,   /* another process of the same uid */
	ROOT_PID = 300,     /* a process of uid 0 */
	STRANGER_PID = 400, /* a process of another uid */
	NEW_PID = 2000,     /* one more live process, for the full-table sets */
	NOBODY_PID = 999,
	FILL_PID_BASE = 1000,
};
#define MAUI_VERSION 7
#define USER_UID 501
#define STRANGER_UID 502
#define N_FILL 256 /* the table must hold this many: checked below */

enum { I_MAUI, I_CALLER, I_ROOT, I_STRANGER, I_NEW, I_FILL };
#define N_PROCS (I_FILL + N_FILL)

static struct proc procs[N_PROCS];

static void init_procs(void)
{
	memset(procs, 0, sizeof(procs));
	procs[I_MAUI] = (struct proc){ MAUI_PID, MAUI_VERSION, { USER_UID }, true };
	procs[I_CALLER] = (struct proc){ CALLER_PID, 3, { USER_UID }, true };
	procs[I_ROOT] = (struct proc){ ROOT_PID, 1, { 0 }, true };
	procs[I_STRANGER] = (struct proc){ STRANGER_PID, 5, { STRANGER_UID }, true };
	procs[I_NEW] = (struct proc){ NEW_PID, 1, { USER_UID }, true };
	for (int i = 0; i < N_FILL; i++)
		procs[I_FILL + i] = (struct proc){ FILL_PID_BASE + i, 1, { USER_UID }, true };
}

static unsigned finds, reles, cred_refs, cred_unrefs;

pid_t proc_pid(proc_t p)
{
	if (lock_held <= 0 && !(in_set_call && p == current_caller))
		procs_outside_lock++;
	return p->pid;
}

proc_t proc_find(pid_t pid)
{
	if (lock_held <= 0)
		procs_outside_lock++;
	for (int i = 0; i < N_PROCS; i++) {
		if (procs[i].alive && procs[i].pid == pid) {
			finds++;
			return &procs[i];
		}
	}
	return PROC_NULL;
}

void proc_rele(proc_t p)
{
	if (lock_held <= 0)
		procs_outside_lock++;
	(void)p;
	reles++;
}

int proc_pidversion(proc_t p)
{
	if (lock_held <= 0 && !(in_set_call && p == current_caller))
		procs_outside_lock++;
	return (int)p->version;
}

kauth_cred_t kauth_cred_proc_ref(proc_t p)
{
	if (lock_held <= 0)
		procs_outside_lock++;
	cred_refs++;
	return &p->cred;
}

uid_t kauth_cred_getuid(kauth_cred_t cred)
{
	if (lock_held <= 0)
		procs_outside_lock++;
	return cred->uid;
}

void kauth_cred_unref(kauth_cred_t *credp)
{
	if (lock_held <= 0)
		procs_outside_lock++;
	cred_unrefs++;
	*credp = NULL;
}

static int permissive = 1;

int dtv_permissive_on(void)
{
	return permissive;
}

/* The block's printf (see the stand-in header's #define): classifies the announcements
 * and remembers the last message, so the checks can read what was printed. */
static unsigned answered_msgs, full_msgs, other_msgs;
static char last_message[256];

int dtv_host_printf(const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	vsnprintf(last_message, sizeof(last_message), fmt, ap);
	va_end(ap);
	if (strncmp(fmt, "dtv: ", 5) == 0) {
		if (strstr(fmt, "given back") != NULL)
			answered_msgs++;
		else if (strstr(fmt, "table full") != NULL)
			full_msgs++;
		else
			other_msgs++;
	}
	va_start(ap, fmt);
	n = vprintf(fmt, ap);
	va_end(ap);
	return n;
}

static unsigned checks, failed;
static void check(bool ok, const char *name, const char *fmt, ...)
{
	va_list ap;
	checks++;
	if (ok) {
		printf("ok %s\n", name);
		return;
	}
	failed++;
	printf("FAIL %s: ", name);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
}

/* The four words of the set (call 0): the profile, its length, the container's path, the
 * path's length.  The block reads the path and copies it; the profile words it ignores. */
struct set_arg {
	uint64_t profile;
	uint64_t profile_len;
	uint64_t path;
	uint64_t path_len;
};

/* The five words of the get (call 4): the pid, a word the pid variant leaves 0 and the token
 * variant fills with the pid's version, the buffer, its size, and a word the pid variant
 * leaves 0 and the token variant sets to 1. */
struct get_arg {
	uint64_t pid;
	uint64_t word1;
	uint64_t buffer;
	uint64_t bufsize;
	uint64_t word4;
};

static char profile[] = "profile";
static char path_maui[] = "/Users/dtv/Library/Containers/com.apple.ax.MauiTTSSupport.MauiAUSP/Data";
static char path_other[] = "/Users/dtv/Library/Containers/com.apple.ax.OtherSynthesizer/Data";
static char path_255[256]; /* 255 characters and the NUL: exactly the buffer */
static char path_256[257]; /* 256 characters and the NUL: one byte too many */
static char buf[1024];

static void reset_table(void)
{
	memset(dtv_sb_containers, 0, sizeof(dtv_sb_containers));
}

/* The harness reads the table directly (single-threaded): how many records name this pid,
 * this pid and version, and how many records there are at all. */
static int count_records(pid_t pid)
{
	int n = 0;
	for (int i = 0; i < DTV_SB_CONTAINER_PATHS; i++)
		if (dtv_sb_containers[i].pid == pid)
			n++;
	return n;
}

static int count_records_version(pid_t pid, uint32_t version)
{
	int n = 0;
	for (int i = 0; i < DTV_SB_CONTAINER_PATHS; i++)
		if (dtv_sb_containers[i].pid == pid && dtv_sb_containers[i].pidversion == version)
			n++;
	return n;
}

static int count_all_records(void)
{
	int n = 0;
	for (int i = 0; i < DTV_SB_CONTAINER_PATHS; i++)
		if (dtv_sb_containers[i].pid != 0)
			n++;
	return n;
}

static const char *recorded_path(pid_t pid)
{
	for (int i = 0; i < DTV_SB_CONTAINER_PATHS; i++)
		if (dtv_sb_containers[i].pid == pid)
			return dtv_sb_containers[i].path;
	return NULL;
}

/* The set is void and records for the caller itself: the harness judges it by the table. */
static void run_set(proc_t caller, const void *path)
{
	struct set_arg arg = { (uint64_t)(uintptr_t)profile, sizeof(profile) - 1,
		(uint64_t)(uintptr_t)path, path != NULL ? strlen(path) : 0 };

	current_caller = caller;
	in_set_call = true;
	dtv_sb_container_set(caller, (user_addr_t)(uintptr_t)&arg);
	in_set_call = false;
}

static int run_get(proc_t caller, uint64_t pid, uint64_t word1, void *buffer, uint64_t bufsize,
    uint64_t word4)
{
	struct get_arg arg = { pid, word1, (uint64_t)(uintptr_t)buffer, bufsize, word4 };
	int ret;

	current_caller = caller;
	in_set_call = false;
	ret = dtv_sb_container_get(caller, (user_addr_t)(uintptr_t)&arg);
	return ret;
}

/* '?' marks a buffer the call must not have written: printable, and no path begins with it. */
#define DIRTY '?'

/* The get of the last call answered with the path, and the buffer holds it. */
static void check_answered(const char *name, int ret, const char *want_path)
{
	/* The buffer is printed bounded: when the call wrote nothing it holds no NUL. */
	check(ret == 1 && strncmp(buf, want_path, sizeof(buf)) == 0, name,
	    "ret %d, buffer \"%.64s\"; wanted ret 1, \"%s\"", ret, buf, want_path);
}

/* The get of the last call was not answered, and the buffer was not written. */
static void check_kept(const char *name, int ret)
{
	check(ret == 0 && buf[0] == DIRTY, name, "ret %d, buffer[0] %#x; wanted ret 0, untouched",
	    ret, buf[0]);
}

static void dirty_buf(void)
{
	memset(buf, DIRTY, sizeof(buf));
}

/* Every fill process gives its own container: 256 self-sets. */
static void fill_table(void)
{
	for (int i = 0; i < N_FILL; i++)
		run_set(&procs[I_FILL + i], path_maui);
}

static void run_sets(void)
{
	const char *recorded;

	reset_table();
	memset(path_255, 'b', sizeof(path_255) - 1);
	path_255[sizeof(path_255) - 1] = '\0';
	memset(path_256, 'c', sizeof(path_256) - 1);
	path_256[sizeof(path_256) - 1] = '\0';

	/* The set records for the caller itself, and for nobody else. */
	run_set(&procs[I_MAUI], path_maui);
	recorded = recorded_path(MAUI_PID);
	check(count_records(MAUI_PID) == 1 && recorded != NULL && strcmp(recorded, path_maui) == 0,
	    "the set is recorded for the caller itself", "records %d, path %s",
	    count_records(MAUI_PID), recorded != NULL ? recorded : "(none)");

	/* A process that sets twice has one record, and the second path wins. */
	run_set(&procs[I_MAUI], path_other);
	recorded = recorded_path(MAUI_PID);
	check(count_records(MAUI_PID) == 1 && recorded != NULL && strcmp(recorded, path_other) == 0,
	    "a process that sets twice has one record", "records %d, path %s",
	    count_records(MAUI_PID), recorded != NULL ? recorded : "(none)");

	/* No path, an empty path, an unreadable path, an unreadable argument: not recorded. */
	run_set(&procs[I_MAUI], NULL);
	check(count_records(MAUI_PID) == 1 && strcmp(recorded_path(MAUI_PID), path_other) == 0,
	    "no path is not recorded", "records %d", count_records(MAUI_PID));
	run_set(&procs[I_MAUI], "");
	check(count_records(MAUI_PID) == 1 && strcmp(recorded_path(MAUI_PID), path_other) == 0,
	    "an empty path is not recorded", "records %d", count_records(MAUI_PID));
	run_set(&procs[I_MAUI], marked);
	check(count_records(MAUI_PID) == 1 && strcmp(recorded_path(MAUI_PID), path_other) == 0,
	    "an unreadable path is not recorded", "records %d", count_records(MAUI_PID));
	current_caller = &procs[I_MAUI];
	in_set_call = true;
	dtv_sb_container_set(&procs[I_MAUI], (user_addr_t)(uintptr_t)marked);
	in_set_call = false;
	check(count_records(MAUI_PID) == 1 && strcmp(recorded_path(MAUI_PID), path_other) == 0,
	    "an unreadable argument is not recorded", "records %d", count_records(MAUI_PID));

	/* The path must fit the buffer: 255 characters do, 256 do not. */
	run_set(&procs[I_MAUI], path_255);
	recorded = recorded_path(MAUI_PID);
	check(count_records(MAUI_PID) == 1 && recorded != NULL && strcmp(recorded, path_255) == 0,
	    "a path of 255 characters is recorded", "records %d", count_records(MAUI_PID));
	run_set(&procs[I_MAUI], path_256);
	recorded = recorded_path(MAUI_PID);
	check(count_records(MAUI_PID) == 1 && recorded != NULL && strcmp(recorded, path_255) == 0,
	    "a path of 256 characters is not recorded", "records %d, path len %zu",
	    count_records(MAUI_PID), recorded != NULL ? strlen(recorded) : 0);

	/* The boot argument and the permissive profile turn the recording off. */
	dtv_sb_container_enabled = 0;
	run_set(&procs[I_MAUI], path_maui);
	check(strcmp(recorded_path(MAUI_PID), path_255) == 0, "dtvsbcontainer=0 records nothing",
	    "path %.20s", recorded_path(MAUI_PID));
	dtv_sb_container_enabled = 1;
	permissive = 0;
	run_set(&procs[I_MAUI], path_maui);
	check(strcmp(recorded_path(MAUI_PID), path_255) == 0, "permissive off records nothing",
	    "path %.20s", recorded_path(MAUI_PID));
	permissive = 1;

	/* A pid used again replaces the dead process's record. */
	reset_table();
	run_set(&procs[I_MAUI], path_maui); /* record (pid, version 7) */
	procs[I_MAUI].alive = false;         /* the process dies */
	procs[I_MAUI].version = MAUI_VERSION + 1; /* and the pid is used again, as version 8 */
	procs[I_MAUI].alive = true;
	run_set(&procs[I_MAUI], path_other);
	recorded = recorded_path(MAUI_PID);
	check(count_records(MAUI_PID) == 1 && count_records_version(MAUI_PID, MAUI_VERSION) == 0 &&
	    count_records_version(MAUI_PID, MAUI_VERSION + 1) == 1 && recorded != NULL &&
	    strcmp(recorded, path_other) == 0,
	    "a pid used again replaces the dead one's record",
	    "records %d, old version %d, new version %d",
	    count_records(MAUI_PID), count_records_version(MAUI_PID, MAUI_VERSION),
	    count_records_version(MAUI_PID, MAUI_VERSION + 1));
	procs[I_MAUI].version = MAUI_VERSION;

	/* The table holds 256 mappings; when all are alive, a set is not recorded, printed once. */
	check(DTV_SB_CONTAINER_PATHS == 256, "the table holds 256 mappings", "holds %d",
	    DTV_SB_CONTAINER_PATHS);
	reset_table();
	fill_table();
	check(count_all_records() == N_FILL, "256 free slots are recorded", "recorded %d",
	    count_all_records());
	run_set(&procs[I_NEW], path_maui);
	check(count_records(NEW_PID) == 0, "a set with all 256 alive is not recorded",
	    "records %d", count_records(NEW_PID));
	check(full_msgs == 1 && strstr(last_message, "table full") != NULL,
	    "the full table is printed", "full messages %u, last \"%s\"", full_msgs, last_message);
	run_set(&procs[I_NEW], path_maui);
	check(count_records(NEW_PID) == 0 && full_msgs == 1, "the full table is printed only once",
	    "records %d, full messages %u", count_records(NEW_PID), full_msgs);

	/* No place free: the first record whose process is gone is taken. */
	reset_table();
	fill_table();
	procs[I_FILL].alive = false; /* the first record's process dies */
	run_set(&procs[I_NEW], path_other);
	check(count_records(NEW_PID) == 1, "a dead process's place is taken",
	    "records %d", count_records(NEW_PID));
	check(count_records(FILL_PID_BASE) == 0, "the dead record is gone", "dead pid records %d",
	    count_records(FILL_PID_BASE));
	dirty_buf();
	check_answered("the taken place answers the new mapping",
	    run_get(&procs[I_NEW], NEW_PID, 0, buf, sizeof(buf), 0), path_other);
	procs[I_FILL].alive = true;

	reset_table();
	fill_table();
	procs[I_FILL].version = 2; /* the first record's pid was recycled */
	run_set(&procs[I_NEW], path_maui);
	check(count_records(NEW_PID) == 1, "a recycled pid's place is taken",
	    "records %d", count_records(NEW_PID));
	check(count_records(FILL_PID_BASE) == 0, "the recycled record is gone",
	    "recycled pid records %d", count_records(FILL_PID_BASE));
	procs[I_FILL].version = 1;
	reset_table();
}

static void run_gets(void)
{
	struct get_arg *heap_get;
	struct set_arg *heap_set;
	int ret;

	reset_table();
	run_set(&procs[I_MAUI], path_maui);
	check(count_records(MAUI_PID) == 1, "setup: the set is recorded", "records %d",
	    count_records(MAUI_PID));

	/* The get PlugInKit makes: the extension asks for its own container. */
	dirty_buf();
	check_answered("the extension's own get is answered",
	    run_get(&procs[I_MAUI], MAUI_PID, 0, buf, sizeof(buf), 0), path_maui);
	dirty_buf();
	check_answered("the audit token variant is answered",
	    run_get(&procs[I_MAUI], MAUI_PID, MAUI_VERSION, buf, sizeof(buf), 1), path_maui);
	dirty_buf();
	check_kept("the token form with a stale pidversion is not answered",
	    run_get(&procs[I_MAUI], MAUI_PID, MAUI_VERSION + 1, buf, sizeof(buf), 1));
	dirty_buf();
	check_answered("the pid form ignores the second word",
	    run_get(&procs[I_MAUI], MAUI_PID, 12345, buf, sizeof(buf), 0), path_maui);

	/* Another process of the same uid, and root, may ask; another uid may not. */
	dirty_buf();
	check_answered("a same-uid process may ask",
	    run_get(&procs[I_CALLER], MAUI_PID, 0, buf, sizeof(buf), 0), path_maui);
	dirty_buf();
	check_answered("root may ask",
	    run_get(&procs[I_ROOT], MAUI_PID, 0, buf, sizeof(buf), 0), path_maui);
	dirty_buf();
	check_kept("another uid's question is not answered",
	    run_get(&procs[I_STRANGER], MAUI_PID, 0, buf, sizeof(buf), 0));

	/* No record, a dead pid, a recycled pid: the stand-in's answer stands. */
	dirty_buf();
	check_kept("a pid with no record is not answered",
	    run_get(&procs[I_MAUI], NOBODY_PID, 0, buf, sizeof(buf), 0));
	procs[I_MAUI].alive = false;
	dirty_buf();
	check_kept("a dead pid is not answered",
	    run_get(&procs[I_CALLER], MAUI_PID, 0, buf, sizeof(buf), 0));
	procs[I_MAUI].alive = true;
	procs[I_MAUI].version = MAUI_VERSION + 1; /* the pid was recycled since the set */
	dirty_buf();
	check_kept("a recycled pid is not answered",
	    run_get(&procs[I_CALLER], MAUI_PID, 0, buf, sizeof(buf), 0));
	procs[I_MAUI].version = MAUI_VERSION;

	/* The buffer must hold the whole path; a truncated path is not an answer. */
	dirty_buf();
	check_kept("a buffer too small is not answered",
	    run_get(&procs[I_MAUI], MAUI_PID, 0, buf, strlen(path_maui), 0));
	dirty_buf();
	check_answered("a buffer of exactly the path is answered",
	    run_get(&procs[I_MAUI], MAUI_PID, 0, buf, strlen(path_maui) + 1, 0), path_maui);
	dirty_buf();
	check_kept("a null buffer is not answered",
	    run_get(&procs[I_MAUI], MAUI_PID, 0, NULL, sizeof(buf), 0));
	dirty_buf();
	check_kept("a buffer of size 0 is not answered",
	    run_get(&procs[I_MAUI], MAUI_PID, 0, buf, 0, 0));
	current_caller = &procs[I_MAUI];
	in_set_call = false;
	ret = dtv_sb_container_get(&procs[I_MAUI], (user_addr_t)(uintptr_t)marked);
	check(ret == 0, "an unreadable argument is not answered", "ret %d", ret);
	dirty_buf();
	check_kept("an unwritable buffer is not answered",
	    run_get(&procs[I_MAUI], MAUI_PID, 0, &refused_cell, sizeof(buf), 0));

	/* The boot argument and the permissive profile turn the answer off. */
	dtv_sb_container_enabled = 0;
	dirty_buf();
	check_kept("dtvsbcontainer=0 answers nothing",
	    run_get(&procs[I_MAUI], MAUI_PID, 0, buf, sizeof(buf), 0));
	dtv_sb_container_enabled = 1;
	permissive = 0;
	dirty_buf();
	check_kept("permissive off answers nothing",
	    run_get(&procs[I_MAUI], MAUI_PID, 0, buf, sizeof(buf), 0));
	permissive = 1;

	/* The pid is a 32-bit value in its word: the high half names no other process. */
	dirty_buf();
	check_answered("the pid sign-extended from 32 bits",
	    run_get(&procs[I_MAUI], 0xffffffff00000000ULL | MAUI_PID, 0, buf, sizeof(buf), 0),
	    path_maui);

	/* The arguments fill malloc'd blocks exactly, so they end where the blocks end: a read
	 * past the last word crosses the end of the block and the sanitizer aborts the run. */
	heap_get = malloc(sizeof(*heap_get));
	*heap_get = (struct get_arg){ MAUI_PID, 0, (uint64_t)(uintptr_t)buf, sizeof(buf), 0 };
	dirty_buf();
	current_caller = &procs[I_MAUI];
	in_set_call = false;
	check_answered("the get reads only its five words",
	    dtv_sb_container_get(&procs[I_MAUI], (user_addr_t)(uintptr_t)heap_get), path_maui);
	free(heap_get);
	reset_table();
	heap_set = malloc(sizeof(*heap_set));
	*heap_set = (struct set_arg){ (uint64_t)(uintptr_t)profile, sizeof(profile) - 1,
		(uint64_t)(uintptr_t)path_maui, strlen(path_maui) };
	current_caller = &procs[I_MAUI];
	in_set_call = true;
	dtv_sb_container_set(&procs[I_MAUI], (user_addr_t)(uintptr_t)heap_set);
	in_set_call = false;
	free(heap_set);
	check(count_records(MAUI_PID) == 1, "the set reads only its four words", "records %d",
	    count_records(MAUI_PID));

	/* Many calls have happened by now; the only prints are the first answer and the full
	 * table, each once. */
	check(answered_msgs == 1, "one message for many answers", "answered messages %u",
	    answered_msgs);
	check(full_msgs == 1, "one message for the full table", "full messages %u", full_msgs);
	check(other_msgs == 0, "no other print", "other messages %u", other_msgs);

	/* The lock's discipline, asserted by the fakes on every call. */
	check(copies_under_lock == 0, "no copy of the user's memory under the lock",
	    "copies under the lock %u", copies_under_lock);
	check(procs_outside_lock == 0, "every question about a process under the lock, but the set's own",
	    "proc questions outside the lock %u", procs_outside_lock);
	check(lock_held == 0 && locks_taken == locks_released && locks_taken > 0,
	    "the lock is always released", "held %d, taken %u, released %u", lock_held,
	    locks_taken, locks_released);

	/* Every process found was released, and every cred taken was dropped. */
	check(finds == reles, "every proc found is released", "finds %u, reles %u", finds, reles);
	check(cred_refs == cred_unrefs, "every cred taken is dropped", "refs %u, unrefs %u",
	    cred_refs, cred_unrefs);
}

int main(void)
{
	init_procs();
	run_sets();
	run_gets();
	printf("%u checks, %u failed\n", checks, failed);
	return failed != 0;
}
