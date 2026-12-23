/*
 * Host harness and fakes for security/mac_dtv_gpudriver.c and for the walk
 * mac_file_check_mmap() gained in security/mac_file.c, both from the patch
 * 0225-security-our-Metal-driver-for-the-Sandbox-profiles-that-map-Apple-s-macOS-route.patch.
 * tests/test_gpudriver.py takes the driver file out of the patches unchanged,
 * extracts the walk's added lines from the same patch into a generated .c file,
 * writes the stand-in headers next to them (dtv_gpudriver_standins.h and a
 * one-line shim per kernel header the driver file includes) and builds this
 * harness with both files under the address and undefined sanitizers; this
 * file includes that one header for the prototypes it implements.
 *
 * The fakes keep the Mac's semantics.  The policies are a list the harness
 * orders per scenario -- "AMFI", "Sandbox", "ASP", "EndpointSecurity" and one
 * without the hook -- each with a programmable answer per file (the mapped
 * file, Apple's file) and a log of its calls (which fileglob, which prot,
 * flags, offset, maxprot in).  The vnodes carry a path, a type, a uid, flags
 * and a platform bit.  vnode_open, vnode_put, fg_alloc_init, fg_set_data,
 * fg_get_data, fg_drop, zalloc_flags and zfree are counted, so that after
 * every check nothing is leaked and nothing released twice.
 *
 * The last part of the harness is an independent model of the rule, written
 * from the header comment of mac_dtv_gpudriver.c and not from its code: every
 * policy with the hook is asked once about the real file, in list order; a
 * refusal stands, except the Sandbox's, which -- when the mapping carries
 * execution, the file is our driver (a regular file under
 * /Library/GPUBundles/DtvMetal.bundle/Contents/, root's, SF_RESTRICTED, a
 * platform binary, not opened for writing), the mapping is private and not
 * writable, and dtvgpudriver is not 0 -- is asked the same question about
 * Apple's file, and that answer counts; a refusal always wins over an
 * allowance.  20,000 random cases from a fixed seed compare the walk against
 * that model.
 *
 * One line per check ("ok <name>" or "FAIL <name>: <what was seen>"), last
 * line "N checks, F failed", exit 1 on any failure.  The argument "off" is the
 * second run: the boot argument dtvgpudriver reads 0 and the Sandbox's first
 * refusal always stands, no file opened.  The argument "short" runs the same
 * directed checks with a small random sweep (the broken-copy runs of
 * tests/test_gpudriver.py).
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

/* errno.h reaches a stand-in header that renames printf: after stdio.h, in a block of its own */
#include <errno.h>

#include <dtv_gpudriver_standins.h>

#undef printf /* the harness's own lines go to the real printf */

/* The paths of the rule, as the header comment of mac_dtv_gpudriver.c names
 * them; Apple's file is the one the patch's DTV_GPUDRIVER_APPLES names. */
#define OUR_PREFIX "/Library/GPUBundles/DtvMetal.bundle/Contents/"
#define OUR_PATH "/Library/GPUBundles/DtvMetal.bundle/Contents/MacOS/DtvMetal"
#define OUR_DYLIB "/Library/GPUBundles/DtvMetal.bundle/Contents/Frameworks/libdtv-air.dylib"
#define APPLE_PATH "/System/Library/Extensions/IOGPUFamily.kext/Contents/Info.plist"

/* ---- the fakes' world ---- */

struct fake_vnode {
	const char *path; /* what vn_getpath answers */
	int getpath_error;
	int getattr_error;
	uint64_t supported; /* the VATTR_BIT_* the vnode supports */
	int va_type;
	uint32_t va_uid;
	uint64_t va_flags;
	bool platform;	/* csfg_get_platform_binary */
	int open_error; /* vnode_open of this path fails with this */
	unsigned opens; /* successful vnode_open calls */
	unsigned puts;	/* vnode_put calls */
};

enum { FILE_REAL, FILE_APPLES, FILE_COUNT };
enum { P_AMFI, P_SANDBOX, P_ASP, P_ES, P_NOHOOK, P_COUNT };

struct call_log {
	int policy;
	int file;
	struct fileglob *fg;
	const char *path; /* the vnode's path, NULL when there is none */
	uint32_t fg_flag;
	bool label_null;
	int prot;
	int flags;
	uint64_t offset;
	int maxprot_in;
};

#define LOG_CAP 8
#define GLOBAL_LOG_CAP 64

struct fake_policy {
	const char *name;
	bool has_hook;
	struct mac_policy_conf conf;
	struct mac_policy_ops ops;
	int answer[FILE_COUNT];	   /* 0 allows, else the refusal's errno */
	int maxp_mode[FILE_COUNT]; /* 0 none, 1 cut (*maxprot &= mask), 2 write value */
	int maxp_mask[FILE_COUNT];
	int maxp_value[FILE_COUNT];
	struct call_log log[LOG_CAP];
	unsigned nlog;
};

static struct fake_policy policies[P_COUNT];
static struct fake_policy *host_objs[P_COUNT];
struct mac_policy_conf *dtv_host_policies[P_COUNT];
unsigned dtv_host_policy_count;
struct mac_policy_conf *dtv_host_sandbox_conf;

static struct fake_vnode real_vnode;   /* the mapped file */
static struct fake_vnode apples_vnode; /* Apple's file */
static struct fileglob real_fg;

/* the scenario */
static int scene_prot, scene_flags, scene_maxprot_init, scene_maxprot_final;
static uint64_t scene_offset;

/* counted fakes */
static unsigned vnode_opens, vnode_puts;
static unsigned fg_allocs, fg_drops;
static unsigned fg_set_datas, fg_get_datas;
static unsigned zallocs, zfrees;
static unsigned pe_calls, osadd_calls, printed_lines, panics;
static int last_open_fmode, last_open_flags;
static const char *last_open_path;
static char panic_msg[160];
static bool bad_put, bad_drop, bad_free, bad_open, log_overflow;
static bool boot_off; /* the "off" run: dtvgpudriver reads 0 */

static struct fileglob **live_fgs;
static unsigned live_fgs_count, live_fgs_cap;

static struct call_log global_log[GLOBAL_LOG_CAP];
static unsigned global_nlog;

static char printed[16][200];

/* vnops is declared by the driver file itself (extern const struct fileops). */
const struct fileops vnops = {0};
zone_t ZV_NAMEI = (zone_t)(uintptr_t)0x1;

/* ---- the hooks of the fake policies ---- */

static const char *fg_path(struct fileglob *fg)
{
	struct fake_vnode *fv;

	if (fg->fg_type != DTYPE_VNODE || fg->fg_data == NULL)
		return NULL;
	fv = (struct fake_vnode *)fg->fg_data;
	if (fv != &real_vnode && fv != &apples_vnode)
		return NULL;
	return fv->path;
}

static void log_call(struct fake_policy *p, struct fileglob *fg, struct label *label, int prot,
		     int flags, uint64_t offset, int *maxprot)
{
	struct call_log *entry;
	int file = fg == &real_fg ? FILE_REAL : FILE_APPLES;

	if (p->nlog >= LOG_CAP || global_nlog >= GLOBAL_LOG_CAP) {
		log_overflow = true;
		return;
	}
	entry = &p->log[p->nlog++];
	entry->policy = (int)(p - policies);
	entry->file = file;
	entry->fg = fg;
	entry->path = fg_path(fg);
	entry->fg_flag = fg->fg_flag;
	entry->label_null = label == NULL;
	entry->prot = prot;
	entry->flags = flags;
	entry->offset = offset;
	entry->maxprot_in = *maxprot;
	global_log[global_nlog++] = *entry;
}

static int policy_hook(struct fake_policy *p, struct ucred *cred, struct fileglob *fg,
		       struct label *label, int prot, int flags, uint64_t offset, int *maxprot)
{
	int file = fg == &real_fg ? FILE_REAL : FILE_APPLES;

	(void)cred;
	log_call(p, fg, label, prot, flags, offset, maxprot);
	switch (p->maxp_mode[file]) {
	case 1:
		*maxprot &= p->maxp_mask[file];
		break;
	case 2:
		*maxprot = p->maxp_value[file];
		break;
	default:
		break;
	}
	return p->answer[file];
}

static int hook_amfi(struct ucred *cred, struct fileglob *fg, struct label *label, int prot,
		     int flags, uint64_t offset, int *maxprot)
{
	return policy_hook(&policies[P_AMFI], cred, fg, label, prot, flags, offset, maxprot);
}

static int hook_sandbox(struct ucred *cred, struct fileglob *fg, struct label *label, int prot,
			int flags, uint64_t offset, int *maxprot)
{
	return policy_hook(&policies[P_SANDBOX], cred, fg, label, prot, flags, offset, maxprot);
}

static int hook_asp(struct ucred *cred, struct fileglob *fg, struct label *label, int prot,
		    int flags, uint64_t offset, int *maxprot)
{
	return policy_hook(&policies[P_ASP], cred, fg, label, prot, flags, offset, maxprot);
}

static int hook_es(struct ucred *cred, struct fileglob *fg, struct label *label, int prot,
		   int flags, uint64_t offset, int *maxprot)
{
	return policy_hook(&policies[P_ES], cred, fg, label, prot, flags, offset, maxprot);
}

static void policies_init(void)
{
	static const char *names[P_COUNT] = {"AMFI", "Sandbox", "ASP", "EndpointSecurity",
					     "NoHook"};

	for (unsigned i = 0; i < P_COUNT; i++) {
		memset(&policies[i], 0, sizeof(policies[i]));
		policies[i].name = names[i];
		policies[i].has_hook = i != P_NOHOOK;
		policies[i].conf.mpc_name = names[i];
		policies[i].conf.mpc_fullname = names[i];
		policies[i].conf.mpc_ops = &policies[i].ops;
	}
	policies[P_AMFI].ops.mpo_file_check_mmap = hook_amfi;
	policies[P_SANDBOX].ops.mpo_file_check_mmap = hook_sandbox;
	policies[P_ASP].ops.mpo_file_check_mmap = hook_asp;
	policies[P_ES].ops.mpo_file_check_mmap = hook_es;
	/* P_NOHOOK keeps a NULL hook, as a policy without the entry point */
	dtv_host_sandbox_conf = &policies[P_SANDBOX].conf;
}

static void set_order(const unsigned *order, unsigned n)
{
	dtv_host_policy_count = n;
	for (unsigned i = 0; i < n; i++) {
		dtv_host_policies[i] = &policies[order[i]].conf;
		host_objs[i] = &policies[order[i]];
	}
}

/* ---- the counted fakes ---- */

int vnode_open(const char *path, int fmode, int cmode, int flags, vnode_t *vpp, vfs_context_t ctx)
{
	(void)cmode;
	(void)ctx;
	vnode_opens++;
	last_open_path = path;
	last_open_fmode = fmode;
	last_open_flags = flags;
	if (strcmp(path, APPLE_PATH) != 0) {
		bad_open = true; /* the rule may open Apple's file and nothing else */
		*vpp = NULLVP;
		return ENOENT;
	}
	if (apples_vnode.open_error != 0) {
		*vpp = NULLVP;
		return apples_vnode.open_error;
	}
	*vpp = (vnode_t)&apples_vnode;
	apples_vnode.opens++;
	return 0;
}

void vnode_put(vnode_t vp)
{
	struct fake_vnode *fv = (struct fake_vnode *)vp;

	vnode_puts++;
	if (vp == NULLVP || (fv != &real_vnode && fv != &apples_vnode)) {
		bad_put = true;
		return;
	}
	fv->puts++;
	if (fv->puts > fv->opens)
		bad_put = true; /* put more often than opened */
}

int vn_getpath(vnode_t vp, char *path, int *len)
{
	struct fake_vnode *fv = (struct fake_vnode *)vp;
	size_t need;

	if (fv->getpath_error != 0)
		return fv->getpath_error;
	need = strlen(fv->path) + 1;
	if ((size_t)*len < need)
		return ENAMETOOLONG;
	memcpy(path, fv->path, need);
	*len = (int)need;
	return 0;
}

int vnode_getattr(vnode_t vp, struct vnode_attr *vap, vfs_context_t ctx)
{
	struct fake_vnode *fv = (struct fake_vnode *)vp;

	(void)ctx;
	if (fv->getattr_error != 0)
		return fv->getattr_error;
	vap->va_supported |= fv->supported;
	if ((fv->supported & VATTR_BIT_va_type) != 0)
		vap->va_type = fv->va_type;
	if ((fv->supported & VATTR_BIT_va_uid) != 0)
		vap->va_uid = fv->va_uid;
	if ((fv->supported & VATTR_BIT_va_flags) != 0)
		vap->va_flags = fv->va_flags;
	return 0;
}

vfs_context_t vfs_context_kernel(void)
{
	static char context;

	return (vfs_context_t)&context;
}

bool csfg_get_platform_binary(struct fileglob *fg)
{
	struct fake_vnode *fv;

	if (fg->fg_type != DTYPE_VNODE || fg->fg_data == NULL)
		return false;
	fv = (struct fake_vnode *)fg->fg_data;
	if (fv != &real_vnode && fv != &apples_vnode)
		return false;
	return fv->platform;
}

struct fileglob *fg_alloc_init(vfs_context_t ctx)
{
	struct fileglob *fg;

	(void)ctx;
	fg = calloc(1, sizeof(*fg));
	if (fg == NULL)
		return NULL;
	if (live_fgs_count == live_fgs_cap) {
		unsigned cap = live_fgs_cap == 0 ? 8 : live_fgs_cap * 2;
		void *grown = realloc(live_fgs, cap * sizeof(*live_fgs));

		if (grown == NULL) {
			free(fg);
			return NULL;
		}
		live_fgs = grown;
		live_fgs_cap = cap;
	}
	fg->fg_type = DTYPE_VNODE; /* as the kernel's fg_alloc_init leaves it */
	live_fgs[live_fgs_count++] = fg;
	fg_allocs++;
	return fg;
}

void fg_set_data(struct fileglob *fg, void *data)
{
	fg_set_datas++;
	fg->fg_data = data;
}

void *fg_get_data(struct fileglob *fg)
{
	fg_get_datas++;
	return fg->fg_data;
}

void fg_drop(struct proc *p, struct fileglob *fg)
{
	(void)p;
	fg_drops++;
	for (unsigned i = 0; i < live_fgs_count; i++) {
		if (live_fgs[i] != fg)
			continue;
		live_fgs[i] = live_fgs[--live_fgs_count];
		free(fg);
		return;
	}
	bad_drop = true; /* never allocated, or dropped twice */
}

void *zalloc_flags(zone_t zone, uint32_t flags)
{
	(void)zone;
	(void)flags; /* Z_WAITOK | Z_ZERO: calloc is both */
	zallocs++;
	return calloc(1, MAXPATHLEN);
}

void zfree(zone_t zone, void *address)
{
	(void)zone;
	zfrees++;
	if (zfrees > zallocs)
		bad_free = true;
	free(address);
}

bool PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int arg_len)
{
	(void)arg_len;
	pe_calls++;
	if (strcmp(arg_string, "dtvgpudriver") != 0 || !boot_off)
		return false; /* another argument, or not set: the file's default of 1 stands */
	*(int *)arg_ptr = 0;
	return true;
}

SInt32 OSAddAtomic(SInt32 amount, SInt32 *address)
{
	SInt32 before = *address;

	osadd_calls++;
	*address = before + amount;
	return before; /* as the kernel's: the value before the addition */
}

void proc_selfname(char *buf, size_t size)
{
	const char *name = "WebProcess";

	if (size > 0) {
		strncpy(buf, name, size - 1);
		buf[size - 1] = '\0';
	}
}

int proc_selfpid(void)
{
	return 404;
}

int dtv_host_printf(const char *fmt, ...)
{
	va_list ap;
	char line[200];

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (printed_lines < sizeof(printed) / sizeof(printed[0]))
		strncpy(printed[printed_lines], line, sizeof(printed[0]) - 1);
	printed_lines++;
	return 0;
}

void panic(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(panic_msg, sizeof(panic_msg), fmt, ap);
	va_end(ap);
	panics++;
}

/* ---- the scenario ---- */

static void scene_reset(void)
{
	static const unsigned default_order[P_COUNT] = {P_AMFI, P_SANDBOX, P_ASP, P_ES, P_NOHOOK};

	memset(&real_vnode, 0, sizeof(real_vnode));
	real_vnode.path = OUR_PATH;
	real_vnode.supported = VATTR_BIT_va_type | VATTR_BIT_va_uid | VATTR_BIT_va_flags;
	real_vnode.va_type = VREG;
	real_vnode.va_uid = 0;
	real_vnode.va_flags = SF_RESTRICTED;
	real_vnode.platform = true;

	memset(&apples_vnode, 0, sizeof(apples_vnode));
	apples_vnode.path = APPLE_PATH;
	apples_vnode.va_type = VREG;
	apples_vnode.platform = true;

	memset(&real_fg, 0, sizeof(real_fg));
	real_fg.fg_type = DTYPE_VNODE;
	real_fg.fg_data = &real_vnode;
	real_fg.fg_flag = FREAD;

	scene_prot = PROT_READ | PROT_EXEC;
	scene_flags = MAP_PRIVATE;
	scene_offset = 0x1000;
	scene_maxprot_init = PROT_READ | PROT_WRITE | PROT_EXEC;
	scene_maxprot_final = 0;

	for (unsigned i = 0; i < P_COUNT; i++) {
		policies[i].answer[FILE_REAL] = 0;
		policies[i].answer[FILE_APPLES] = 0;
		policies[i].maxp_mode[FILE_REAL] = 0;
		policies[i].maxp_mode[FILE_APPLES] = 0;
		policies[i].maxp_mask[FILE_REAL] = 0;
		policies[i].maxp_mask[FILE_APPLES] = 0;
		policies[i].maxp_value[FILE_REAL] = 0;
		policies[i].maxp_value[FILE_APPLES] = 0;
		policies[i].nlog = 0;
	}
	set_order(default_order, P_COUNT);
	global_nlog = 0;
}

/* ---- counters and checks ---- */

struct counts {
	unsigned vnode_opens, vnode_puts, fg_allocs, fg_drops, fg_set_datas, fg_get_datas;
	unsigned zallocs, zfrees, osadd, printed, panics, pe;
	unsigned apples_opens, apples_puts;
};

static void counts_read(struct counts *c)
{
	c->vnode_opens = vnode_opens;
	c->vnode_puts = vnode_puts;
	c->fg_allocs = fg_allocs;
	c->fg_drops = fg_drops;
	c->fg_set_datas = fg_set_datas;
	c->fg_get_datas = fg_get_datas;
	c->zallocs = zallocs;
	c->zfrees = zfrees;
	c->osadd = osadd_calls;
	c->printed = printed_lines;
	c->panics = panics;
	c->pe = pe_calls;
	c->apples_opens = apples_vnode.opens;
	c->apples_puts = apples_vnode.puts;
}

#define DELTA(field) (a.field - b.field)

/* Every vnode opened is put exactly once, every fileglob allocated is dropped
 * exactly once, every zalloc freed, and nothing released twice. */
static bool counters_balance(void)
{
	struct counts c;

	counts_read(&c);
	if (bad_put || bad_drop || bad_free || bad_open || log_overflow)
		return false;
	if (c.zallocs != c.zfrees)
		return false;
	if (live_fgs_count != 0)
		return false;
	if (real_vnode.opens != real_vnode.puts)
		return false;
	if (apples_vnode.opens != apples_vnode.puts)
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
		printf(" [a vnode, a fileglob or a zalloc is left, or released twice]");
	printf("\n");
}

/* ---- running the walk under test ---- */

static int run_walk(void)
{
	int maxprot = scene_maxprot_init;
	int error =
	    mac_file_check_mmap(NULL, &real_fg, scene_prot, scene_flags, scene_offset, &maxprot);

	scene_maxprot_final = maxprot;
	return error;
}

/* ---- the independent model, written from the header comment, not from the code ---- */

static bool model_enabled = true;

/* "A file of our driver" is a regular file under the driver's folder, root's,
 * SF_RESTRICTED, a platform binary, not opened for writing. */
static bool model_our_file(void)
{
	if (real_fg.fg_type != DTYPE_VNODE || real_fg.fg_data == NULL)
		return false;
	if (real_vnode.getpath_error != 0)
		return false;
	if (strncmp(real_vnode.path, OUR_PREFIX, strlen(OUR_PREFIX)) != 0)
		return false;
	if ((real_fg.fg_flag & FWRITE) != 0)
		return false;
	if (real_vnode.getattr_error != 0)
		return false;
	if ((real_vnode.supported & (VATTR_BIT_va_type | VATTR_BIT_va_uid | VATTR_BIT_va_flags)) !=
	    (VATTR_BIT_va_type | VATTR_BIT_va_uid | VATTR_BIT_va_flags))
		return false;
	if (real_vnode.va_type != VREG)
		return false;
	if (real_vnode.va_uid != 0)
		return false;
	if ((real_vnode.va_flags & SF_RESTRICTED) == 0)
		return false;
	if (!real_vnode.platform)
		return false;
	return true;
}

struct model_entry {
	unsigned policy;
	int file;
};

static struct model_entry model_log[2 * P_COUNT];
static unsigned model_nlog;

/* Every policy with the hook is asked once about the real file, in list order.
 * A refusal stands, except the Sandbox's: when the mapping carries execution,
 * the file is our driver, the mapping is private and not writable and the
 * switch is on, the Sandbox is asked the same question about Apple's file and
 * that answer counts.  A refusal always wins over an allowance; every refusal
 * of one case carries the same errno, so which of them is kept cannot matter. */
static int model_run(void)
{
	int error = 0;
	bool our = model_our_file();
	bool mapping = (scene_prot & PROT_EXEC) != 0 && (scene_prot & PROT_WRITE) == 0 &&
		       (scene_flags & MAP_PRIVATE) != 0;

	model_nlog = 0;
	for (unsigned i = 0; i < dtv_host_policy_count; i++) {
		struct fake_policy *p = host_objs[i];
		int e;

		if (!p->has_hook)
			continue;
		model_log[model_nlog].policy = (unsigned)(p - policies);
		model_log[model_nlog].file = FILE_REAL;
		model_nlog++;
		e = p->answer[FILE_REAL];
		if (e != 0 && p == &policies[P_SANDBOX] && model_enabled && mapping && our) {
			model_log[model_nlog].policy = P_SANDBOX;
			model_log[model_nlog].file = FILE_APPLES;
			model_nlog++;
			if (p->answer[FILE_APPLES] == 0)
				e = 0; /* "that answer counts" */
				       /* else the first refusal stands */
		}
		if (e != 0 && error == 0)
			error = e;
	}
	return error;
}

static unsigned model_apples_questions(void)
{
	unsigned n = 0;

	for (unsigned i = 0; i < model_nlog; i++)
		if (model_log[i].file == FILE_APPLES)
			n++;
	return n;
}

static bool global_log_matches_model(void)
{
	if (global_nlog != model_nlog)
		return false;
	for (unsigned i = 0; i < model_nlog; i++)
		if (global_log[i].policy != (int)model_log[i].policy ||
		    global_log[i].file != model_log[i].file)
			return false;
	return true;
}

/* ---- the random cases ---- */

static uint64_t rng_state = 0x9e3779b97f4a7c15ULL; /* fixed seed */

static uint64_t rng_next(void)
{
	uint64_t x = rng_state;

	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	rng_state = x;
	return x * 0x2545f4914f6cdd1dULL;
}

static unsigned rng_below(unsigned n)
{
	return (unsigned)(rng_next() % n);
}

static bool rng_chance(unsigned percent)
{
	return rng_below(100) < percent;
}

static void scene_random(void)
{
	static const char *paths[] = {
	    OUR_PATH,
	    OUR_PATH,
	    OUR_PATH,
	    OUR_DYLIB,
	    OUR_DYLIB,
	    "/Library/GPUBundles/DtvMetal.bundle",
	    "/Library/GPUBundles/DtvMetal.bundle/Contents",
	    "/Library/GPUBundles/DtvMetal.bundleX/Contents/MacOS/DtvMetal",
	    "/Library/GPUBundles/Other.bundle/Contents/MacOS/Other",
	    "/System/Volumes/Data/Library/GPUBundles/DtvMetal.bundle/Contents/MacOS/DtvMetal",
	    "/tmp/elsewhere.dylib",
	    APPLE_PATH,
	};
	static const int types[] = {VREG, VREG, VREG, VREG, VREG, VREG, VDIR, VLNK};
	static const uint32_t uids[] = {0, 0, 0, 0, 0, 0, 501, 1000};
	static const int errnos[] = {EPERM, EACCES, ENOENT, EIO};
	unsigned order[P_COUNT] = {P_AMFI, P_SANDBOX, P_ASP, P_ES, P_NOHOOK};
	int case_errno;

	scene_reset();
	real_vnode.path = paths[rng_below((unsigned)(sizeof(paths) / sizeof(paths[0])))];
	real_vnode.getpath_error = rng_chance(5) ? EIO : 0;
	real_vnode.getattr_error = rng_chance(5) ? EIO : 0;
	real_vnode.supported = 0;
	if (rng_chance(95))
		real_vnode.supported |= VATTR_BIT_va_type;
	if (rng_chance(95))
		real_vnode.supported |= VATTR_BIT_va_uid;
	if (rng_chance(95))
		real_vnode.supported |= VATTR_BIT_va_flags;
	real_vnode.va_type = types[rng_below((unsigned)(sizeof(types) / sizeof(types[0])))];
	real_vnode.va_uid = uids[rng_below((unsigned)(sizeof(uids) / sizeof(uids[0])))];
	real_vnode.va_flags = rng_chance(80) ? SF_RESTRICTED : 0;
	real_vnode.platform = rng_chance(80);
	real_fg.fg_type = rng_chance(95) ? DTYPE_VNODE : DTYPE_SOCKET;
	real_fg.fg_data = rng_chance(98) ? (void *)&real_vnode : NULL;
	real_fg.fg_flag = rng_chance(90) ? FREAD : (FREAD | FWRITE);
	scene_prot = 0;
	if (rng_chance(70))
		scene_prot |= PROT_READ;
	if (rng_chance(25))
		scene_prot |= PROT_WRITE;
	if (rng_chance(75))
		scene_prot |= PROT_EXEC;
	scene_flags = 0;
	if (rng_chance(75))
		scene_flags |= MAP_PRIVATE;
	if (rng_chance(20))
		scene_flags |= MAP_SHARED;
	scene_offset = rng_next();
	scene_maxprot_init = 0;
	if (rng_chance(80))
		scene_maxprot_init |= PROT_READ;
	if (rng_chance(60))
		scene_maxprot_init |= PROT_WRITE;
	if (rng_chance(80))
		scene_maxprot_init |= PROT_EXEC;
	case_errno = errnos[rng_below((unsigned)(sizeof(errnos) / sizeof(errnos[0])))];
	for (unsigned i = P_COUNT - 1; i > 0; i--) {
		unsigned j = rng_below(i + 1);
		unsigned t = order[i];

		order[i] = order[j];
		order[j] = t;
	}
	set_order(order, P_COUNT);
	for (unsigned i = 0; i < P_COUNT; i++) {
		struct fake_policy *p = &policies[i];

		p->answer[FILE_REAL] = rng_chance(50) ? 0 : case_errno;
		p->answer[FILE_APPLES] = rng_chance(50) ? 0 : case_errno;
		/* A refusing answer may write anything into maxprot (the walk undoes
		 * it); an allowing answer about the real file only cuts (a growth
		 * there is the panic guard's case, tested directed); the answer about
		 * Apple's file is contained by the rule's own &=. */
		if (p->answer[FILE_REAL] != 0)
			p->maxp_mode[FILE_REAL] = (int)rng_below(3);
		else
			p->maxp_mode[FILE_REAL] = rng_chance(50) ? 1 : 0;
		p->maxp_mode[FILE_APPLES] = (int)rng_below(3);
		p->maxp_mask[FILE_REAL] = (int)rng_next();
		p->maxp_mask[FILE_APPLES] = (int)rng_next();
		p->maxp_value[FILE_REAL] = (int)rng_next();
		p->maxp_value[FILE_APPLES] = (int)rng_next();
	}
}

static void random_case(unsigned index)
{
	char name[64];
	struct counts b, a;
	int got, want;
	bool ok_rule, ok_maxprot;

	scene_random();
	counts_read(&b);
	got = run_walk();
	counts_read(&a);
	want = model_run();

	ok_rule = got == want && global_log_matches_model() &&
		  DELTA(apples_opens) == model_apples_questions() &&
		  (model_enabled || DELTA(osadd) == 0);
	snprintf(name, sizeof(name), "random %u rule", index);
	check(ok_rule, name, "answer %d (model %d), %u questions (model %u), %u apples opens", got,
	      want, global_nlog, model_nlog, DELTA(apples_opens));

	ok_maxprot = ((unsigned)scene_maxprot_final & ~(unsigned)scene_maxprot_init) == 0 &&
		     DELTA(panics) == 0;
	snprintf(name, sizeof(name), "random %u maxprot", index);
	check(ok_maxprot, name, "maxprot %#x from %#x, %u panics", scene_maxprot_final,
	      scene_maxprot_init, DELTA(panics));
}

/* ---- the directed checks ---- */

/* The good case: our driver, private read+execute, the Sandbox refuses and
 * accepts Apple's file.  Allowed; the Sandbox asked exactly twice, the second
 * time about Apple's file; every other policy asked exactly once. */
static void check_good_case(const char *name, const char *path)
{
	struct counts b, a;
	struct call_log *first, *second;
	int error;
	bool second_ok, others_ok;

	scene_reset();
	real_vnode.path = path;
	policies[P_SANDBOX].answer[FILE_REAL] = EPERM;
	policies[P_SANDBOX].answer[FILE_APPLES] = 0;
	counts_read(&b);
	error = run_walk();
	counts_read(&a);

	check(error == 0, name, "answer %d, wanted 0 (allowed, as Apple's own driver is)", error);
	check(DELTA(apples_opens) == 1 && DELTA(apples_puts) == 1 && DELTA(fg_allocs) == 1 &&
		  DELTA(fg_drops) == 1,
	      name, "Apple's file opened %u, put %u, fileglob alloc %u drop %u",
	      DELTA(apples_opens), DELTA(apples_puts), DELTA(fg_allocs), DELTA(fg_drops));
	check(policies[P_SANDBOX].nlog == 2, name, "the Sandbox asked %u times, wanted 2",
	      policies[P_SANDBOX].nlog);
	first = &policies[P_SANDBOX].log[0];
	second = &policies[P_SANDBOX].log[1];
	second_ok = first->file == FILE_REAL && first->fg == &real_fg && first->path != NULL &&
		    strcmp(first->path, path) == 0 && second->file == FILE_APPLES &&
		    second->fg != &real_fg && second->path != NULL &&
		    strcmp(second->path, APPLE_PATH) == 0 && second->fg_flag == FREAD &&
		    second->label_null && second->prot == first->prot &&
		    second->flags == first->flags && second->offset == first->offset &&
		    first->prot == scene_prot && first->flags == scene_flags &&
		    first->offset == scene_offset && last_open_fmode == FREAD &&
		    last_open_path != NULL && strcmp(last_open_path, APPLE_PATH) == 0;
	check(
	    second_ok, name,
	    "second question: file %d path %s flag %#x label_null %d prot %d flags %d offset %llu",
	    second->file, second->path != NULL ? second->path : "(none)", second->fg_flag,
	    second->label_null, second->prot, second->flags, (unsigned long long)second->offset);
	others_ok = policies[P_NOHOOK].nlog == 0;
	for (unsigned i = 0; i < P_COUNT; i++) {
		if (i == P_SANDBOX || !policies[i].has_hook)
			continue;
		if (policies[i].nlog != 1 || policies[i].log[0].file != FILE_REAL ||
		    policies[i].log[0].fg != &real_fg)
			others_ok = false;
	}
	check(others_ok, name, "another policy was not asked exactly once with the real file");
	check(DELTA(osadd) == 1 && DELTA(printed) == 1, name,
	      "the changed answer printed %u lines, wanted 1", DELTA(printed));
	check(b.printed < 16 &&
		  strstr(printed[b.printed], "allowed, as Apple's own driver is") != NULL,
	      name, "the printed line does not report the allowed mapping");
	check(DELTA(panics) == 0 && scene_maxprot_final == scene_maxprot_init, name,
	      "maxprot %#x from %#x, %u panics", scene_maxprot_final, scene_maxprot_init,
	      DELTA(panics));
}

/* No line for a file outside our folder, and no question about Apple's file. */
enum outside_kind { OUT_FOLDER, OUT_DATA, OUT_GETPATH, OUT_DTYPE, OUT_NULLVP, OUT_NOEXEC };

static void check_outside(const char *name, enum outside_kind kind)
{
	struct counts b, a;
	int error;

	scene_reset();
	policies[P_SANDBOX].answer[FILE_REAL] = EPERM;
	policies[P_SANDBOX].answer[FILE_APPLES] = 0;
	switch (kind) {
	case OUT_FOLDER:
		real_vnode.path = "/tmp/elsewhere.dylib";
		break;
	case OUT_DATA:
		real_vnode.path = "/System/Volumes/Data/Library/GPUBundles/DtvMetal.bundle/"
				  "Contents/MacOS/DtvMetal";
		break;
	case OUT_GETPATH:
		real_vnode.getpath_error = EIO;
		break;
	case OUT_DTYPE:
		real_fg.fg_type = DTYPE_SOCKET;
		break;
	case OUT_NULLVP:
		real_fg.fg_data = NULL;
		break;
	case OUT_NOEXEC:
		scene_prot = PROT_READ;
		break;
	}
	counts_read(&b);
	error = run_walk();
	counts_read(&a);
	check(error == EPERM, name, "answer %d, wanted the first refusal %d", error, EPERM);
	check(DELTA(osadd) == 0 && DELTA(printed) == 0, name,
	      "a line was printed for a file outside the folder");
	check(DELTA(apples_opens) == 0 && policies[P_SANDBOX].nlog == 1, name,
	      "Apple's file was opened, or the Sandbox asked %u times", policies[P_SANDBOX].nlog);
}

/* Each condition of "a file of our driver" alone missing: the first refusal
 * stands and Apple's file is never opened. */
enum lack_kind {
	LACK_FOLDER,
	LACK_BUNDLEX,
	LACK_OTHERBUNDLE,
	LACK_BUNDLE,
	LACK_CONTENTS,
	LACK_DATA,
	LACK_GETPATH,
	LACK_DIR,
	LACK_SYMLINK,
	LACK_UID,
	LACK_RESTRICTED,
	LACK_GETATTR,
	LACK_NO_TYPE,
	LACK_NO_UID,
	LACK_NO_FLAGS,
	LACK_PLATFORM,
	LACK_FWRITE,
	LACK_WRITE,
	LACK_SHARED,
	LACK_DTYPE,
	LACK_NULLVP,
	LACK_NOEXEC
};

static void check_lack(const char *name, enum lack_kind kind, bool want_say)
{
	struct counts b, a;
	int error;

	scene_reset();
	policies[P_SANDBOX].answer[FILE_REAL] = EPERM;
	policies[P_SANDBOX].answer[FILE_APPLES] = 0;
	switch (kind) {
	case LACK_FOLDER:
		real_vnode.path = "/tmp/elsewhere.dylib";
		break;
	case LACK_BUNDLEX:
		real_vnode.path = "/Library/GPUBundles/DtvMetal.bundleX/Contents/MacOS/DtvMetal";
		break;
	case LACK_OTHERBUNDLE:
		real_vnode.path = "/Library/GPUBundles/Other.bundle/Contents/MacOS/Other";
		break;
	case LACK_BUNDLE:
		real_vnode.path = "/Library/GPUBundles/DtvMetal.bundle";
		break;
	case LACK_CONTENTS:
		real_vnode.path = "/Library/GPUBundles/DtvMetal.bundle/Contents";
		break;
	case LACK_DATA:
		real_vnode.path = "/System/Volumes/Data/Library/GPUBundles/DtvMetal.bundle/"
				  "Contents/MacOS/DtvMetal";
		break;
	case LACK_GETPATH:
		real_vnode.getpath_error = EIO;
		break;
	case LACK_DIR:
		real_vnode.va_type = VDIR;
		break;
	case LACK_SYMLINK:
		real_vnode.va_type = VLNK;
		break;
	case LACK_UID:
		real_vnode.va_uid = 501;
		break;
	case LACK_RESTRICTED:
		real_vnode.va_flags = 0;
		break;
	case LACK_GETATTR:
		real_vnode.getattr_error = EIO;
		break;
	case LACK_NO_TYPE:
		real_vnode.supported &= ~VATTR_BIT_va_type;
		break;
	case LACK_NO_UID:
		real_vnode.supported &= ~VATTR_BIT_va_uid;
		break;
	case LACK_NO_FLAGS:
		real_vnode.supported &= ~VATTR_BIT_va_flags;
		break;
	case LACK_PLATFORM:
		real_vnode.platform = false;
		break;
	case LACK_FWRITE:
		real_fg.fg_flag = FREAD | FWRITE;
		break;
	case LACK_WRITE:
		scene_prot |= PROT_WRITE;
		break;
	case LACK_SHARED:
		scene_flags = MAP_SHARED;
		break;
	case LACK_DTYPE:
		real_fg.fg_type = DTYPE_SOCKET;
		break;
	case LACK_NULLVP:
		real_fg.fg_data = NULL;
		break;
	case LACK_NOEXEC:
		scene_prot = PROT_READ;
		break;
	}
	counts_read(&b);
	error = run_walk();
	counts_read(&a);
	check(error == EPERM, name, "answer %d, wanted the first refusal %d", error, EPERM);
	check(DELTA(apples_opens) == 0 && DELTA(fg_allocs) == 0 && policies[P_SANDBOX].nlog == 1,
	      name, "Apple's file opened %u, fileglob alloc %u, Sandbox asked %u",
	      DELTA(apples_opens), DELTA(fg_allocs), policies[P_SANDBOX].nlog);
	check(DELTA(osadd) == (want_say ? 1u : 0u), name,
	      want_say ? "the refusal was not reported in the log"
		       : "a line was printed for a file outside the folder");
}

/* Another policy refuses, before or after the Sandbox in the list, with the
 * Sandbox accepting at once, refusing and allowing Apple's file, or refusing
 * both: the final answer is a refusal, and the Sandbox's second answer does
 * not change it. */
static void check_other_refuses(unsigned pidx, bool before_sandbox, unsigned variant)
{
	static const char *names[P_COUNT] = {"AMFI", "Sandbox", "ASP", "EndpointSecurity",
					     "NoHook"};
	unsigned order[P_COUNT];
	unsigned others[2], n = 0;
	struct counts b, a;
	char name[96];
	int p_errno, error;
	bool want_refusal_only;

	for (unsigned i = 0; i < P_COUNT; i++)
		if (i != pidx && i != P_SANDBOX && i != P_NOHOOK)
			others[n++] = i;
	if (before_sandbox) {
		order[0] = pidx;
		order[1] = P_SANDBOX;
		order[2] = others[0];
		order[3] = others[1];
	} else {
		order[0] = others[0];
		order[1] = others[1];
		order[2] = P_SANDBOX;
		order[3] = pidx;
	}
	order[4] = P_NOHOOK;

	scene_reset();
	set_order(order, P_COUNT);
	p_errno = pidx == P_AMFI ? EACCES : pidx == P_ASP ? EPERM : EIO;
	policies[pidx].answer[FILE_REAL] = p_errno;
	policies[pidx].answer[FILE_APPLES] = 0; /* allows: the refusal must stand on its own */
	switch (variant) {
	case 0: /* the Sandbox accepts at once */
		policies[P_SANDBOX].answer[FILE_REAL] = 0;
		policies[P_SANDBOX].answer[FILE_APPLES] = 0;
		break;
	case 1: /* the Sandbox refuses, and allows Apple's file */
		policies[P_SANDBOX].answer[FILE_REAL] = ENOTDIR;
		policies[P_SANDBOX].answer[FILE_APPLES] = 0;
		break;
	default: /* the Sandbox refuses both */
		policies[P_SANDBOX].answer[FILE_REAL] = ENOTDIR;
		policies[P_SANDBOX].answer[FILE_APPLES] = ENAMETOOLONG;
		break;
	}
	counts_read(&b);
	error = run_walk();
	counts_read(&a);

	snprintf(name, sizeof(name), "%s refuses, %s the Sandbox, Sandbox variant %u", names[pidx],
		 before_sandbox ? "before" : "after", variant);
	want_refusal_only = variant != 2;
	if (want_refusal_only)
		check(error == p_errno, name, "answer %d, wanted the other policy's refusal %d",
		      error, p_errno);
	else
		check(error != 0, name, "answer 0: no refusal stands");
	check(policies[pidx].nlog == 1 && policies[pidx].log[0].file == FILE_REAL, name,
	      "the refusing policy was asked %u times", policies[pidx].nlog);
	check(policies[P_SANDBOX].nlog == (variant == 0 ? 1u : 2u), name,
	      "the Sandbox asked %u times", policies[P_SANDBOX].nlog);
	check(DELTA(apples_opens) == (variant == 0 ? 0u : 1u), name, "Apple's file opened %u times",
	      DELTA(apples_opens));
}

static void run_default(bool short_run)
{
	struct counts b, a;
	int error;
	unsigned random_cases = short_run ? 300 : 20000;

	model_enabled = true;

	/* 1. the good case, and the same for a library in Contents/Frameworks */
	check_good_case("good: the driver", OUR_PATH);
	check_good_case("good: libdtv-air.dylib in Contents/Frameworks", OUR_DYLIB);

	/* 10. no line for a file outside our folder (asked while the line budget
	 * is still fresh, and checked through the say counter, which the budget
	 * cannot mask) */
	check_outside("outside: another folder", OUT_FOLDER);
	check_outside("outside: the Data volume spelling", OUT_DATA);
	check_outside("outside: vn_getpath fails", OUT_GETPATH);
	check_outside("outside: not a vnode fileglob", OUT_DTYPE);
	check_outside("outside: a NULL vnode", OUT_NULLVP);
	check_outside("outside: no PROT_EXEC", OUT_NOEXEC);

	/* 2. the Sandbox refuses both: the first refusal's errno is returned */
	scene_reset();
	policies[P_SANDBOX].answer[FILE_REAL] = EACCES;
	policies[P_SANDBOX].answer[FILE_APPLES] = EPERM;
	counts_read(&b);
	error = run_walk();
	counts_read(&a);
	check(error == EACCES, "refuses both: the first refusal's errno",
	      "answer %d, wanted %d (not the second answer's %d)", error, EACCES, EPERM);
	check(policies[P_SANDBOX].nlog == 2 && DELTA(apples_opens) == 1,
	      "refuses both: asked twice", "asked %u, opened %u", policies[P_SANDBOX].nlog,
	      DELTA(apples_opens));

	/* 3. the Sandbox accepts at once: no file opened, no second question */
	scene_reset();
	policies[P_SANDBOX].answer[FILE_REAL] = 0;
	policies[P_SANDBOX].answer[FILE_APPLES] = EPERM;
	counts_read(&b);
	error = run_walk();
	counts_read(&a);
	check(error == 0, "accepts at once: allowed", "answer %d", error);
	check(DELTA(apples_opens) == 0 && DELTA(fg_allocs) == 0 && DELTA(zallocs) == 0 &&
		  policies[P_SANDBOX].nlog == 1 && DELTA(osadd) == 0,
	      "accepts at once: nothing asked", "opened %u, alloc %u, zalloc %u, asked %u",
	      DELTA(apples_opens), DELTA(fg_allocs), DELTA(zallocs), policies[P_SANDBOX].nlog);

	/* 4. another policy refuses, in every position and Sandbox variant */
	for (unsigned p = 0; p < P_COUNT; p++) {
		if (p == P_SANDBOX || p == P_NOHOOK)
			continue;
		for (unsigned before = 0; before <= 1; before++)
			for (unsigned variant = 0; variant <= 2; variant++)
				check_other_refuses(p, before != 0, variant);
	}

	/* 5. each condition alone missing refuses, and Apple's file is never opened */
	check_lack("lacks: another folder", LACK_FOLDER, false);
	check_lack("lacks: DtvMetal.bundleX", LACK_BUNDLEX, false);
	check_lack("lacks: Other.bundle", LACK_OTHERBUNDLE, false);
	check_lack("lacks: the bundle itself", LACK_BUNDLE, false);
	check_lack("lacks: Contents without what follows", LACK_CONTENTS, false);
	check_lack("lacks: the Data volume spelling", LACK_DATA, false);
	check_lack("lacks: vn_getpath fails", LACK_GETPATH, false);
	check_lack("lacks: a directory", LACK_DIR, true);
	check_lack("lacks: a symbolic link", LACK_SYMLINK, true);
	check_lack("lacks: uid 501", LACK_UID, true);
	check_lack("lacks: SF_RESTRICTED absent", LACK_RESTRICTED, true);
	check_lack("lacks: attributes fail", LACK_GETATTR, true);
	check_lack("lacks: va_type not supported", LACK_NO_TYPE, true);
	check_lack("lacks: va_uid not supported", LACK_NO_UID, true);
	check_lack("lacks: va_flags not supported", LACK_NO_FLAGS, true);
	check_lack("lacks: not a platform binary", LACK_PLATFORM, true);
	check_lack("lacks: opened FREAD|FWRITE", LACK_FWRITE, true);
	check_lack("lacks: PROT_WRITE added", LACK_WRITE, true);
	check_lack("lacks: MAP_SHARED", LACK_SHARED, true);
	check_lack("lacks: not a vnode fileglob", LACK_DTYPE, false);
	check_lack("lacks: a NULL vnode", LACK_NULLVP, false);
	check_lack("lacks: no PROT_EXEC", LACK_NOEXEC, false);

	/* 6. vnode_open of Apple's file fails: the refusal stands, nothing leaked */
	scene_reset();
	apples_vnode.open_error = EIO;
	policies[P_SANDBOX].answer[FILE_REAL] = EPERM;
	policies[P_SANDBOX].answer[FILE_APPLES] = 0;
	counts_read(&b);
	error = run_walk();
	counts_read(&a);
	check(error == EPERM, "open fails: the refusal stands", "answer %d, wanted %d", error,
	      EPERM);
	check(DELTA(vnode_opens) == 1 && DELTA(apples_opens) == 0 && DELTA(apples_puts) == 0 &&
		  DELTA(fg_allocs) == 0 && policies[P_SANDBOX].nlog == 1,
	      "open fails: nothing leaked", "opens %u got %u put %u alloc %u asked %u",
	      DELTA(vnode_opens), DELTA(apples_opens), DELTA(apples_puts), DELTA(fg_allocs),
	      policies[P_SANDBOX].nlog);
	check(DELTA(zallocs) == 1 && DELTA(zfrees) == 1 && DELTA(osadd) == 1,
	      "open fails: the path buffer balanced", "zalloc %u zfree %u say %u", DELTA(zallocs),
	      DELTA(zfrees), DELTA(osadd));

	/* 7. a policy other than the Sandbox passed directly to
	 * dtv_gpudriver_check_mmap(): its refusal comes back unchanged, and a
	 * refusal of 0 comes back 0 with no question asked */
	for (unsigned p = 0; p < P_COUNT; p++) {
		char name[64];
		int maxprot, r;

		if (p == P_SANDBOX || p == P_NOHOOK)
			continue;
		scene_reset();
		policies[p].answer[FILE_APPLES] = 0;
		counts_read(&b);
		maxprot = scene_maxprot_init;
		r = dtv_gpudriver_check_mmap(&policies[p].conf, NULL, &real_fg, scene_prot,
					     scene_flags, scene_offset, &maxprot, EACCES);
		counts_read(&a);
		snprintf(name, sizeof(name), "direct: %s's refusal unchanged", policies[p].name);
		check(r == EACCES && maxprot == scene_maxprot_init, name,
		      "returned %d, maxprot %#x", r, maxprot);
		snprintf(name, sizeof(name), "direct: %s asked nothing", policies[p].name);
		check(DELTA(apples_opens) == 0 && policies[p].nlog == 0 && DELTA(osadd) == 0 &&
			  DELTA(zallocs) == 0,
		      name, "opened %u, asked %u", DELTA(apples_opens), policies[p].nlog);
		/* refusal 0 comes back 0 with no question asked */
		scene_reset();
		counts_read(&b);
		maxprot = scene_maxprot_init;
		r = dtv_gpudriver_check_mmap(&policies[p].conf, NULL, &real_fg, scene_prot,
					     scene_flags, scene_offset, &maxprot, 0);
		counts_read(&a);
		snprintf(name, sizeof(name), "direct: %s with refusal 0 asks nothing",
			 policies[p].name);
		check(r == 0 && maxprot == scene_maxprot_init && DELTA(apples_opens) == 0 &&
			  policies[p].nlog == 0 && DELTA(osadd) == 0 && DELTA(zallocs) == 0,
		      name, "returned %d, opened %u", r, DELTA(apples_opens));
	}
	scene_reset();
	counts_read(&b);
	{
		int maxprot = scene_maxprot_init;
		int r =
		    dtv_gpudriver_check_mmap(&policies[P_SANDBOX].conf, NULL, &real_fg, scene_prot,
					     scene_flags, scene_offset, &maxprot, 0);

		counts_read(&a);
		check(r == 0 && maxprot == scene_maxprot_init && DELTA(apples_opens) == 0 &&
			  policies[P_SANDBOX].nlog == 0 && DELTA(osadd) == 0 && DELTA(zallocs) == 0,
		      "direct: refusal 0 comes back 0, no question asked", "returned %d", r);
	}
	scene_reset();
	scene_prot = PROT_READ;
	counts_read(&b);
	{
		int maxprot = scene_maxprot_init;
		int r =
		    dtv_gpudriver_check_mmap(&policies[P_SANDBOX].conf, NULL, &real_fg, scene_prot,
					     scene_flags, scene_offset, &maxprot, EPERM);

		counts_read(&a);
		check(r == EPERM && DELTA(apples_opens) == 0 && policies[P_SANDBOX].nlog == 0 &&
			  DELTA(osadd) == 0,
		      "direct: no PROT_EXEC asks nothing", "returned %d", r);
	}

	/* 8. the maximum protections */
	/* a refusing Sandbox that also cut maxprot leaves no trace when the
	 * second answer allows */
	scene_reset();
	scene_maxprot_init = PROT_READ | PROT_EXEC;
	policies[P_SANDBOX].answer[FILE_REAL] = EPERM;
	policies[P_SANDBOX].maxp_mode[FILE_REAL] = 2;
	policies[P_SANDBOX].maxp_value[FILE_REAL] = PROT_READ | PROT_WRITE | PROT_EXEC;
	policies[P_SANDBOX].answer[FILE_APPLES] = 0;
	counts_read(&b);
	error = run_walk();
	counts_read(&a);
	check(error == 0 && scene_maxprot_final == scene_maxprot_init && DELTA(panics) == 0,
	      "maxprot: the first answer's cut leaves no trace", "answer %d, maxprot %#x from %#x",
	      error, scene_maxprot_final, scene_maxprot_init);
	/* the cut made by the second answer is kept */
	scene_reset();
	scene_maxprot_init = PROT_READ | PROT_EXEC;
	policies[P_SANDBOX].answer[FILE_REAL] = EPERM;
	policies[P_SANDBOX].answer[FILE_APPLES] = 0;
	policies[P_SANDBOX].maxp_mode[FILE_APPLES] = 1;
	policies[P_SANDBOX].maxp_mask[FILE_APPLES] = PROT_READ;
	counts_read(&b);
	error = run_walk();
	counts_read(&a);
	check(error == 0 && scene_maxprot_final == PROT_READ && DELTA(panics) == 0,
	      "maxprot: the second answer's cut is kept", "answer %d, maxprot %#x, wanted %#x",
	      error, scene_maxprot_final, PROT_READ);
	/* the second answer cannot grow maxprot, whatever it writes */
	scene_reset();
	scene_maxprot_init = PROT_READ | PROT_EXEC;
	policies[P_SANDBOX].answer[FILE_REAL] = EPERM;
	policies[P_SANDBOX].answer[FILE_APPLES] = 0;
	policies[P_SANDBOX].maxp_mode[FILE_APPLES] = 2;
	policies[P_SANDBOX].maxp_value[FILE_APPLES] = PROT_READ | PROT_WRITE | PROT_EXEC;
	counts_read(&b);
	error = run_walk();
	counts_read(&a);
	check(error == 0 && scene_maxprot_final == scene_maxprot_init && DELTA(panics) == 0,
	      "maxprot: the second answer cannot grow it", "answer %d, maxprot %#x from %#x", error,
	      scene_maxprot_final, scene_maxprot_init);
	/* a refusing policy's write into maxprot is undone */
	scene_reset();
	scene_maxprot_init = PROT_READ | PROT_EXEC;
	policies[P_AMFI].answer[FILE_REAL] = EACCES;
	policies[P_AMFI].maxp_mode[FILE_REAL] = 2;
	policies[P_AMFI].maxp_value[FILE_REAL] = PROT_READ | PROT_WRITE | PROT_EXEC;
	counts_read(&b);
	error = run_walk();
	counts_read(&a);
	check(error == EACCES && scene_maxprot_final == scene_maxprot_init && DELTA(panics) == 0,
	      "maxprot: a refusing policy's write is undone", "answer %d, maxprot %#x from %#x",
	      error, scene_maxprot_final, scene_maxprot_init);
	/* an allowing policy that grows maxprot trips the panic guard */
	scene_reset();
	scene_maxprot_init = PROT_READ | PROT_EXEC;
	policies[P_AMFI].answer[FILE_REAL] = 0;
	policies[P_AMFI].maxp_mode[FILE_REAL] = 2;
	policies[P_AMFI].maxp_value[FILE_REAL] = PROT_READ | PROT_WRITE | PROT_EXEC;
	counts_read(&b);
	error = run_walk();
	counts_read(&a);
	check(DELTA(panics) == 1, "maxprot: growth by an allowing policy panics", "%u panics (%s)",
	      DELTA(panics), panic_msg);

	/* 10. over 100 answers that each mean to print a line, never more than
	 * eight lines are printed */
	for (unsigned i = 0; i < 120; i++) {
		char name[64];

		scene_reset();
		switch (i % 4) {
		case 0:
			real_vnode.va_uid = 501;
			break;
		case 1:
			real_vnode.va_flags = 0;
			break;
		case 2:
			real_vnode.platform = false;
			break;
		default:
			real_vnode.va_type = VDIR;
			break;
		}
		policies[P_SANDBOX].answer[FILE_REAL] = EPERM;
		counts_read(&b);
		error = run_walk();
		counts_read(&a);
		snprintf(name, sizeof(name), "flood %u answer", i);
		check(error == EPERM, name, "answer %d", error);
		snprintf(name, sizeof(name), "flood %u say", i);
		check(DELTA(osadd) == 1, name, "the answer meant to print %u lines", DELTA(osadd));
	}
	check(printed_lines == 8, "eight lines over 100 answers, and no more", "printed %u lines",
	      printed_lines);
	check(osadd_calls > 100, "over 100 answers meant to print", "%u says", osadd_calls);

	/* 11. the random cases against the independent model */
	for (unsigned i = 0; i < random_cases; i++)
		random_case(i);

	/* the boot argument is read once and kept */
	check(pe_calls == 1, "the boot argument is read once and kept",
	      "PE_parse_boot_argn called %u times", pe_calls);
	check(counters_balance(), "no leak at the end", "the counters do not balance");
}

/* The second run, chosen by the argument "off": dtvgpudriver reads 0, the
 * first refusal always stands and no file is opened. */
static void run_off(void)
{
	struct counts b, a;
	int error;

	model_enabled = false;

	scene_reset();
	policies[P_SANDBOX].answer[FILE_REAL] = EPERM;
	policies[P_SANDBOX].answer[FILE_APPLES] = 0;
	counts_read(&b);
	error = run_walk();
	counts_read(&a);
	check(error == EPERM, "off: the first refusal stands", "answer %d, wanted %d", error,
	      EPERM);
	check(DELTA(apples_opens) == 0 && DELTA(fg_allocs) == 0 && policies[P_SANDBOX].nlog == 1 &&
		  DELTA(osadd) == 0 && DELTA(zallocs) == 0,
	      "off: no file opened, no second question", "opened %u, asked %u", DELTA(apples_opens),
	      policies[P_SANDBOX].nlog);

	scene_reset();
	counts_read(&b);
	error = run_walk();
	counts_read(&a);
	check(error == 0 && DELTA(apples_opens) == 0, "off: all allow answers 0", "answer %d",
	      error);

	scene_reset();
	policies[P_AMFI].answer[FILE_REAL] = EACCES;
	policies[P_SANDBOX].answer[FILE_REAL] = EPERM;
	policies[P_SANDBOX].answer[FILE_APPLES] = 0;
	counts_read(&b);
	error = run_walk();
	counts_read(&a);
	check(error != 0 && DELTA(apples_opens) == 0 && policies[P_AMFI].nlog == 1 &&
		  policies[P_SANDBOX].nlog == 1,
	      "off: another policy's refusal stands too", "answer %d, opened %u", error,
	      DELTA(apples_opens));

	for (unsigned i = 0; i < 2000; i++)
		random_case(i);

	check(pe_calls == 1, "off: the boot argument is read once and kept",
	      "PE_parse_boot_argn called %u times", pe_calls);
	check(counters_balance(), "off: no leak at the end", "the counters do not balance");
}

int main(int argc, char **argv)
{
	policies_init();
	if (argc == 1) {
		run_default(false);
	} else if (argc == 2 && strcmp(argv[1], "off") == 0) {
		boot_off = true;
		run_off();
	} else if (argc == 2 && strcmp(argv[1], "short") == 0) {
		run_default(true);
	} else {
		fprintf(stderr, "usage: %s [off|short]\n", argv[0]);
		return 2;
	}
	printf("%u checks, %u failed\n", checks, failed);
	free(live_fgs);
	return failed != 0;
}
