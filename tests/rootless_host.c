/*
 * Host harness and fakes for security/mac_dtv_rootless.c (patches 0101, 0151, 0191): the answer
 * of macOS's rootless check, __mac_syscall("Sandbox", 2, arg), in the kernel built for macOS's
 * userland.  tests/test_rootless.py extracts the file from the patches, writes the stand-in
 * headers next to it (dtv_rootless_standins.h and a one-line shim per kernel header the file
 * includes) and builds this harness with the file unchanged under the sanitizers; this file
 * includes that one header for the prototypes it implements.
 *
 * The fakes keep the Mac's semantics: copyin, copyout and copyinstr answer EFAULT for address 0
 * and for an address the test marks bad, and copyinstr answers ENAMETOOLONG when the string does
 * not fit; vnode_lookup answers from a small table of paths, vnode_getattr from the fake vnode's
 * flags, vn_getpath from its resolved path.  The fakes count: every vnode got is put exactly
 * once, every zalloc freed, every fd dropped, and the counters are checked after every check.
 *
 * One line per check ("ok <name>" or "FAIL <name>: <what was seen>"), last line
 * "N checks, F failed", exit 1 on any failure.  The argument "sf0" is the second run: the boot
 * argument dtv_rootless_sf reads 0 and every call must answer 0 and write nothing.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dtv_rootless_standins.h>

int dtv_rootless_syscall(proc_t p, int call, user_addr_t uarg);

/* The call and the shapes of the argument, as the file's comment lays them out. */
#define ROOTLESS_CALL 2
#define BY_PATH 1
#define BY_FD 0xf0
#define ROOTLESS_FLAGS 0x20000005ULL
#define RESULT_SENTINEL 0xdeadbeefcafebabeULL /* never an answer: 0, 1 or an errno */

/* The 13 words of the argument, the harness's own copy: word 0 is where the answer is written,
 * word 1 must be 1, word 2 the operation, word 3 the type (1 path, 0xf0 fd), word 4 the path or
 * the descriptor, word 5 the flags, word 7 the storage class.  The layout is checked against the
 * file's, not shared with it. */
struct rootless_arg {
	uint64_t result;
	uint64_t one;
	uint64_t operation;
	uint64_t type;
	uint64_t subject;
	uint64_t flags;
	uint64_t zero;
	uint64_t storage_class;
	uint64_t tail[5];
};

/* Addresses the copies must refuse: 0 always, plus the ones the test marks. */
static user_addr_t bad_addresses[8];
static unsigned bad_count;

static void mark_bad(user_addr_t address)
{
	bad_addresses[bad_count++] = address;
}

static bool is_bad(user_addr_t address)
{
	if (address == 0)
		return true;
	for (unsigned i = 0; i < bad_count; i++)
		if (bad_addresses[i] == address)
			return true;
	return false;
}

int copyin(user_addr_t from, void *to, size_t size)
{
	if (is_bad(from))
		return EFAULT;
	memcpy(to, (const void *)(uintptr_t)from, size);
	return 0;
}

int copyout(const void *from, user_addr_t to, size_t size)
{
	if (is_bad(to))
		return EFAULT;
	memcpy((void *)(uintptr_t)to, from, size);
	return 0;
}

int copyinstr(user_addr_t from, char *to, size_t size, size_t *done)
{
	const char *s;
	size_t n = 0;

	if (is_bad(from)) {
		if (done != NULL)
			*done = 0;
		return EFAULT;
	}
	s = (const char *)(uintptr_t)from;
	while (n < size && s[n] != '\0') /* at most size bytes read, as the kernel's does */
		n++;
	if (n == size) { /* no NUL in the first size bytes: the string does not fit */
		if (done != NULL)
			*done = size;
		return ENAMETOOLONG;
	}
	memcpy(to, s, n + 1);
	if (done != NULL)
		*done = n + 1;
	return 0;
}

/* The table of paths vnode_lookup knows, with the flags and resolved path of each. */
struct fake_vnode {
	const char *path;  /* the spelling the lookup is asked for */
	const char *rpath; /* what vn_getpath answers */
	uint64_t flags;    /* va_flags */
	int error;         /* when != 0, the lookup fails with this errno */
	unsigned gets;     /* successful lookups */
	unsigned puts;     /* vnode_put calls */
};

enum {
	VN_APPLE,    /* /apple/plist, carries SF_RESTRICTED */
	VN_USER,     /* /user/plist, no flag */
	VN_GPU,      /* under /Library/GPUBundles/ */
	VN_GPU_DATA, /* the same directory by its Data-volume spelling */
	VN_GPU_X,    /* /Library/GPUBundlesX: beside the directory, not under it */
	VN_MISSING,  /* names nothing: ENOENT */
	VN_NOTDIR,   /* names nothing: ENOTDIR */
	VN_PERM,     /* names nothing: EPERM */
	VN_ERR,      /* the test sets the error, for the sweep of 1..106 */
	VN_COUNT
};

static struct fake_vnode vnodes[VN_COUNT] = {
	[VN_APPLE] = {"/apple/plist", "/apple/plist", SF_RESTRICTED, 0, 0, 0},
	[VN_USER] = {"/user/plist", "/user/plist", 0, 0, 0, 0},
	[VN_GPU] = {"/Library/GPUBundles/DtvMetal.bundle",
		    "/Library/GPUBundles/DtvMetal.bundle", 0, 0, 0, 0},
	[VN_GPU_DATA] = {"/Data/GPUBundles/DtvMetal.bundle",
			 "/System/Volumes/Data/Library/GPUBundles/DtvMetal.bundle", 0, 0, 0, 0},
	[VN_GPU_X] = {"/Library/GPUBundlesX/a", "/Library/GPUBundlesX/a", 0, 0, 0, 0},
	[VN_MISSING] = {"/missing", NULL, 0, ENOENT, 0, 0},
	[VN_NOTDIR] = {"/notdir/x", NULL, 0, ENOTDIR, 0, 0},
	[VN_PERM] = {"/perm", NULL, 0, EPERM, 0, 0},
	[VN_ERR] = {"/err", NULL, 0, 0, 0, 0},
};

/* The descriptors file_vnode knows. */
struct fake_fd {
	int fd;
	struct fake_vnode *vp; /* the vnode of the file, NULL when the descriptor is bad */
	int error;             /* EBADF for a bad descriptor */
	unsigned gets;         /* successful file_vnode calls */
	unsigned drops;        /* file_drop calls */
};

enum { FD_RESTRICTED, FD_PLAIN, FD_BAD, FD_COUNT };

static struct fake_fd fds[FD_COUNT] = {
	[FD_RESTRICTED] = {3, &vnodes[VN_APPLE], 0, 0, 0},
	[FD_PLAIN] = {4, &vnodes[VN_USER], 0, 0, 0},
	[FD_BAD] = {99, NULL, EBADF, 0, 0},
};

static unsigned zallocs, zfrees;
static bool bad_put, bad_drop, bad_free;

int vnode_lookup(const char *path, int flags, vnode_t *vpp, vfs_context_t ctx)
{
	(void)flags;
	(void)ctx;
	for (unsigned i = 0; i < VN_COUNT; i++) {
		if (strcmp(path, vnodes[i].path) != 0)
			continue;
		if (vnodes[i].error != 0) {
			*vpp = NULLVP;
			return vnodes[i].error;
		}
		*vpp = (vnode_t)&vnodes[i];
		vnodes[i].gets++;
		return 0;
	}
	*vpp = NULLVP;
	return ENOENT; /* a path the table does not know names nothing */
}

int vnode_getattr(vnode_t vp, struct vnode_attr *vap, vfs_context_t ctx)
{
	struct fake_vnode *fv = (struct fake_vnode *)vp;

	(void)ctx;
	vap->va_supported |= VATTR_BIT_va_flags; /* the fake vnode supports va_flags */
	vap->va_flags = fv->flags;
	return 0;
}

void vnode_put(vnode_t vp)
{
	struct fake_vnode *fv = (struct fake_vnode *)vp;

	if (vp == NULLVP) {
		bad_put = true;
		return;
	}
	fv->puts++;
	if (fv->puts > fv->gets)
		bad_put = true; /* put more often than got */
}

int vn_getpath(vnode_t vp, char *path, int *len)
{
	struct fake_vnode *fv = (struct fake_vnode *)vp;
	size_t need = strlen(fv->rpath) + 1;

	if ((size_t)*len < need)
		return ENAMETOOLONG;
	memcpy(path, fv->rpath, need);
	*len = (int)need;
	return 0;
}

vfs_context_t vfs_context_current(void)
{
	static char context;

	return (vfs_context_t)&context;
}

int file_vnode(int fd, vnode_t *vpp)
{
	for (unsigned i = 0; i < FD_COUNT; i++) {
		if (fds[i].fd != fd)
			continue;
		if (fds[i].error != 0) {
			*vpp = NULLVP;
			return fds[i].error;
		}
		*vpp = (vnode_t)fds[i].vp;
		fds[i].gets++;
		return 0;
	}
	*vpp = NULLVP;
	return EBADF;
}

void file_drop(int fd)
{
	for (unsigned i = 0; i < FD_COUNT; i++) {
		if (fds[i].fd != fd)
			continue;
		fds[i].drops++;
		if (fds[i].drops > fds[i].gets)
			bad_drop = true; /* dropped more often than got */
		return;
	}
	bad_drop = true; /* a descriptor that was never got */
}

zone_t ZV_NAMEI = (zone_t)(uintptr_t)0x1;

void *zalloc_flags(zone_t zone, uint32_t flags)
{
	(void)zone;
	(void)flags; /* Z_WAITOK | Z_ZERO: calloc is both, and a namei block is a path */
	zallocs++;
	return calloc(1, MAXPATHLEN);
}

void zfree(zone_t zone, void *address)
{
	(void)zone;
	zfrees++;
	if (zfrees > zallocs)
		bad_free = true; /* freed more often than allocated */
	free(address);
}

static unsigned pe_calls;
static bool sf_off; /* the "sf0" run: the boot argument dtv_rootless_sf reads 0 */

bool PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int arg_len)
{
	(void)arg_len;
	pe_calls++;
	if (strcmp(arg_string, "dtv_rootless_sf") != 0 || !sf_off)
		return false; /* another argument, or not set: the file's default of 1 stands */
	*(int *)arg_ptr = 0;
	return true;
}

bool OSCompareAndSwap(int32_t old_value, int32_t new_value, int32_t *address)
{
	if (*address != old_value)
		return false;
	*address = new_value;
	return true;
}

static int fake_permissive; /* what dtv_permissive_on() answers */

int dtv_permissive_on(void)
{
	return fake_permissive;
}

/* Every vnode got is put exactly once, every zalloc freed, every fd dropped. */
static bool counters_balance(void)
{
	if (bad_put || bad_drop || bad_free || zallocs != zfrees)
		return false;
	for (unsigned i = 0; i < VN_COUNT; i++)
		if (vnodes[i].gets != vnodes[i].puts)
			return false;
	for (unsigned i = 0; i < FD_COUNT; i++)
		if (fds[i].gets != fds[i].drops)
			return false;
	return true;
}

static unsigned checks, failed;

static void check(bool ok, const char *name, const char *fmt, ...)
{
	va_list ap;
	bool balanced = counters_balance();

	checks++;
	if (ok && balanced) {
		printf("ok %s\n", name);
		return;
	}
	failed++;
	printf("FAIL %s: ", name);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	if (!balanced)
		printf(" [a vnode, a zalloc or an fd is left]");
	printf("\n");
}

static uint64_t result_word; /* the cell word 0 of the argument points at */
static int last_ret;
static uint64_t last_result; /* RESULT_SENTINEL when the call wrote nothing */

static int run_raw(int call, user_addr_t uarg)
{
	result_word = RESULT_SENTINEL;
	last_ret = dtv_rootless_syscall(NULL, call, uarg);
	last_result = result_word;
	return last_ret;
}

static int run_call(struct rootless_arg *arg, int call)
{
	arg->result = (user_addr_t)(uintptr_t)&result_word;
	return run_raw(call, (user_addr_t)(uintptr_t)arg);
}

static void check_answer(const char *name, int want_ret, uint64_t want_result)
{
	check(last_ret == want_ret && last_result == want_result, name,
	    "ret %d, result %llu; wanted ret %d, result %llu", last_ret,
	    (unsigned long long)last_result, want_ret, (unsigned long long)want_result);
}

static void check_silent(const char *name, int want_ret)
{
	check(last_ret == want_ret && last_result == RESULT_SENTINEL, name,
	    "ret %d, result %llu; wanted ret %d and nothing written", last_ret,
	    (unsigned long long)last_result, want_ret);
}

static char op_file_write_data[] = "file-write-data";
static char op_mach_lookup[] = "mach-lookup";
static char class_kext_mgmt[] = "KernelExtensionManagement";
static char class_other[] = "OtherClass";
static char path_apple[] = "/apple/plist";
static char marked[32]; /* a readable address the test marks bad */

static void arg_init(struct rootless_arg *arg, uint64_t type, uint64_t subject, const char *cls)
{
	memset(arg, 0, sizeof(*arg));
	arg->one = 1;
	arg->operation = (uint64_t)(uintptr_t)op_file_write_data;
	arg->type = type;
	arg->subject = subject;
	arg->flags = ROOTLESS_FLAGS;
	arg->storage_class = cls != NULL ? (uint64_t)(uintptr_t)cls : 0;
}

/* One call of the check with a path (or a descriptor), the common shape of the argument. */
static void ask_path(const char *path, const char *cls)
{
	struct rootless_arg arg;

	arg_init(&arg, BY_PATH, (uint64_t)(uintptr_t)path, cls);
	run_call(&arg, ROOTLESS_CALL);
}

static void ask_fd(int fd)
{
	struct rootless_arg arg;

	arg_init(&arg, BY_FD, (uint64_t)(uint32_t)fd, NULL);
	run_call(&arg, ROOTLESS_CALL);
}

static void run_default(void)
{
	struct rootless_arg arg;
	char long_path[1100];
	char name[64];
	static const int other_calls[] = {0, 1, 3, 4, 5, 6, 100};

	/* A path that exists: the answer is its SF_RESTRICTED flag, nothing else. */
	ask_path("/apple/plist", NULL);
	check_answer("path with SF_RESTRICTED answers 1", 0, 1);
	ask_path("/user/plist", NULL);
	check_answer("path without SF_RESTRICTED answers 0", 0, 0);

	/* A path that names nothing: the call succeeds, the answer is the lookup's error. */
	ask_path("/missing", NULL);
	check_answer("missing path answers ENOENT (2)", 0, ENOENT);
	ask_path("/notdir/x", NULL);
	check_answer("path under a plain file answers ENOTDIR (20)", 0, ENOTDIR);
	memset(long_path, 'a', sizeof(long_path) - 1);
	long_path[sizeof(long_path) - 1] = '\0';
	ask_path(long_path, NULL);
	check_answer("path longer than MAXPATHLEN answers ENAMETOOLONG (63)", 0, ENAMETOOLONG);

	/* A path pointer that cannot be read: the call fails and writes nothing. */
	ask_path(NULL, NULL);
	check_silent("null path pointer returns EFAULT, nothing written", EFAULT);
	ask_path(marked, NULL);
	check_silent("unreadable path pointer returns EFAULT, nothing written", EFAULT);

	/* EPERM has the value 1: it is answered 0, never "trusted". */
	ask_path("/perm", NULL);
	check_answer("lookup EPERM answers 0, never 1", 0, 0);

	/* Every error 1..106: never 1 (EFAULT fails the call, EPERM answers 0). */
	for (int e = 1; e <= 106; e++) {
		vnodes[VN_ERR].error = e;
		ask_path("/err", NULL);
		snprintf(name, sizeof(name), "lookup error %d never answers 1", e);
		if (e == EFAULT)
			check_silent(name, EFAULT);
		else if (e == EPERM)
			check_answer(name, 0, 0);
		else
			check_answer(name, 0, (uint64_t)e);
	}
	vnodes[VN_ERR].error = 0;

	/* By descriptor: the file's vnode, dropped exactly once. */
	ask_fd(3);
	check_answer("fd of a restricted file answers 1", 0, 1);
	ask_fd(4);
	check_answer("fd of an unrestricted file answers 0", 0, 0);
	ask_fd(99);
	check_silent("bad descriptor returns EBADF, nothing written", EBADF);

	/* The class KernelExtensionManagement, under the permissive profile only. */
	fake_permissive = 1;
	ask_path("/Library/GPUBundles/DtvMetal.bundle", class_kext_mgmt);
	check_answer("class KernelExtensionManagement under /Library/GPUBundles answers 1", 0, 1);
	ask_path("/Data/GPUBundles/DtvMetal.bundle", class_kext_mgmt);
	check_answer("class KernelExtensionManagement under the Data volume answers 1", 0, 1);
	ask_path("/Library/GPUBundlesX/a", class_kext_mgmt);
	check_answer("class KernelExtensionManagement beside GPUBundles answers 0", 0, 0);
	fake_permissive = 0;
	ask_path("/Library/GPUBundles/DtvMetal.bundle", class_kext_mgmt);
	check_answer("the same path with the permissive profile off answers 0", 0, 0);
	fake_permissive = 1;
	ask_path("/Library/GPUBundles/DtvMetal.bundle", class_other);
	check_answer("another class answers 0", 0, 0);
	ask_path("/missing", class_kext_mgmt);
	check_answer("a missing path of that class answers its errno, not 1", 0, ENOENT);
	ask_path("/apple/plist", marked);
	check_answer("an unreadable class string still answers from SF_RESTRICTED", 0, 1);
	fake_permissive = 0;

	/* Any other layout keeps the stub's answer: success, nothing written. */
	arg_init(&arg, BY_PATH, (uint64_t)(uintptr_t)path_apple, NULL);
	arg.one = 2;
	run_call(&arg, ROOTLESS_CALL);
	check_silent("word 1 not 1 answers 0 and writes nothing", 0);
	arg_init(&arg, BY_PATH, (uint64_t)(uintptr_t)path_apple, NULL);
	arg.flags = 0x20000004ULL;
	run_call(&arg, ROOTLESS_CALL);
	check_silent("other flags answer 0 and write nothing", 0);
	arg_init(&arg, BY_PATH, (uint64_t)(uintptr_t)path_apple, NULL);
	arg.type = 7;
	run_call(&arg, ROOTLESS_CALL);
	check_silent("another type answers 0 and writes nothing", 0);
	arg_init(&arg, BY_PATH, (uint64_t)(uintptr_t)path_apple, NULL);
	arg.operation = (uint64_t)(uintptr_t)op_mach_lookup;
	run_call(&arg, ROOTLESS_CALL);
	check_silent("another operation answers 0 and writes nothing", 0);
	arg_init(&arg, BY_PATH, (uint64_t)(uintptr_t)path_apple, NULL);
	arg.operation = (uint64_t)(uintptr_t)marked;
	run_call(&arg, ROOTLESS_CALL);
	check_silent("an unreadable operation answers 0 and writes nothing", 0);
	run_raw(ROOTLESS_CALL, (user_addr_t)(uintptr_t)marked);
	check_silent("an unreadable argument answers 0 and writes nothing", 0);
	arg_init(&arg, BY_PATH, (uint64_t)(uintptr_t)path_apple, NULL);
	arg.result = (user_addr_t)(uintptr_t)marked;
	run_raw(ROOTLESS_CALL, (user_addr_t)(uintptr_t)&arg);
	check_silent("an unwritable result returns EFAULT", EFAULT);

	/* Call numbers other than 2 keep the stub's answer too. */
	for (unsigned i = 0; i < sizeof(other_calls) / sizeof(other_calls[0]); i++) {
		int call = other_calls[i];

		arg_init(&arg, BY_PATH, (uint64_t)(uintptr_t)path_apple, NULL);
		run_call(&arg, call);
		snprintf(name, sizeof(name), "call %d answers 0 and writes nothing", call);
		check_silent(name, 0);
	}

	/* The boot argument is read once and kept in the file's static. */
	check(pe_calls == 1, "the boot argument is read once and kept",
	    "PE_parse_boot_argn called %u times", pe_calls);
	check(counters_balance(), "no leak: every vnode put, every zalloc freed, every fd dropped",
	    "the counters do not balance");
}

/* The second run, chosen by the argument "sf0": dtv_rootless_sf reads 0, the answer is off. */
static void run_sf0(void)
{
	struct rootless_arg arg;

	ask_path("/apple/plist", NULL);
	check_silent("sf=0: a restricted path answers 0 and writes nothing", 0);
	ask_path("/missing", NULL);
	check_silent("sf=0: a missing path answers 0 and writes nothing", 0);
	ask_fd(3);
	check_silent("sf=0: a restricted fd answers 0 and writes nothing", 0);
	arg_init(&arg, BY_PATH, (uint64_t)(uintptr_t)path_apple, NULL);
	arg.one = 2;
	run_call(&arg, ROOTLESS_CALL);
	check_silent("sf=0: another layout answers 0 and writes nothing", 0);
	run_raw(3, (user_addr_t)(uintptr_t)&arg);
	check_silent("sf=0: another call number answers 0 and writes nothing", 0);
	check(pe_calls == 1, "sf=0: the boot argument is read once and kept",
	    "PE_parse_boot_argn called %u times", pe_calls);
}

int main(int argc, char **argv)
{
	mark_bad((user_addr_t)(uintptr_t)marked);

	if (argc == 1) {
		run_default();
	} else if (argc == 2 && strcmp(argv[1], "sf0") == 0) {
		sf_off = true;
		run_sf0();
	} else {
		fprintf(stderr, "usage: %s [sf0]\n", argv[0]);
		return 2;
	}
	printf("%u checks, %u failed\n", checks, failed);
	return failed != 0;
}
