/*
 * Host harness and fakes for the block dtv_sb_lookup_answer() of bsd/kern/amfi_static.c
 * (patch 0192), the Sandbox stand-in's answer to launchd's "mach-lookup" check of a service.
 * tests/test_sblookup.py rebuilds the file from the patches, cuts the block out (from the
 * TUNABLE line to the closing brace of dtv_sb_lookup_answer) and writes it next to the
 * stand-in header dtv_sblookup_standins.h, included here before the block; the test builds
 * the whole under the sanitizers.  One line per check, last "N checks, F failed".
 * SPDX-License-Identifier: MIT
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dtv_sblookup_standins.h>
#include <sblookup_block.h>
#undef printf

/* The 13 words of the argument, the harness's own copy of the layout: word 0 is where the
 * verdict is written, 1 the pid, 2 the operation's name, 3 the filter, 4 the service's name. */
struct sblookup_arg {
	uint64_t verdict;
	uint64_t pid;
	uint64_t operation;
	uint64_t filter;
	uint64_t service;
	uint64_t tail[8]; /* the block reads the first five words only */
};
_Static_assert(sizeof(struct sblookup_arg) == 13 * sizeof(uint64_t), "13 words of 64 bits");
#define VERDICT_SENTINEL 0xdeadbeefcafebabeULL /* never an answer: the verdict is 1 */
#define FILTER 6 /* a service's name, as the block's own comment lays the filter out */
enum { DASD_PID = 42, OTHER_PID = 43, DASDX_PID = 44, DAS_PID = 45, NOBODY_PID = 999 };
static uint64_t verdict_cell; /* the cell word 0 of the argument points at */
static uint64_t refused_cell; /* a cell the copies refuse, so that copyout fails on it */
static int last_ret;
static uint64_t last_verdict; /* VERDICT_SENTINEL when the call wrote nothing */
static char op_lookup[] = "mach-lookup";
static char svc_charging[] = "com.apple.OSIntelligence.charging";
static char svc_intelligence[] = "com.apple.OSIntelligence";
static char svc_battery[] = "com.apple.OSIntelligence.battery";
static char svc_charging2[] = "com.apple.OSIntelligence.charging2";
static char svc_long[80]; /* filled in run_default: no NUL in its first 64 bytes */
static char marked[32];   /* a readable address the test uses as unreadable */

/* The fakes keep the Mac's semantics: the copies answer EFAULT for address 0 and for the
 * addresses the test uses as unreadable, and copyinstr answers ENAMETOOLONG when too long. */
static bool is_bad(user_addr_t address)
{
	return address == 0 || address == (user_addr_t)(uintptr_t)marked ||
	    address == (user_addr_t)(uintptr_t)&refused_cell;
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
	size_t n = 0;
	int error = is_bad(from) ? EFAULT : 0;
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

/* proc_name knows dasd and the near-misses; a pid nobody has copies nothing. */
void proc_name(pid_t pid, char *buf, size_t size)
{
	const char *name = "";
	switch (pid) {
	case DASD_PID: name = "dasd"; break;
	case OTHER_PID: name = "otherd"; break;
	case DASDX_PID: name = "dasdx"; break; /* begins with dasd, is not dasd */
	case DAS_PID: name = "das"; break;     /* shorter than dasd */
	}
	snprintf(buf, size, "%s", name); /* truncated, as the kernel's */
}

/* The block's printf (see the stand-in header's #define): counts the announcements. */
static unsigned announcements;

int dtv_host_printf(const char *fmt, ...)
{
	va_list ap;
	int n;
	if (strncmp(fmt, "dtv: ", 5) == 0)
		announcements++;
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

static int run_raw(user_addr_t uarg)
{
	verdict_cell = VERDICT_SENTINEL;
	last_ret = dtv_sb_lookup_answer(uarg);
	last_verdict = verdict_cell;
	return last_ret;
}
/* The check of the last call: its return and the verdict cell. */
static void check_call(const char *name, int want_ret, uint64_t want_verdict)
{
	check(last_ret == want_ret && last_verdict == want_verdict, name,
	    "ret %d, verdict %llu; wanted ret %d, verdict %llu", last_ret,
	    (unsigned long long)last_verdict, want_ret, (unsigned long long)want_verdict);
}
static void arg_init(struct sblookup_arg *arg, uint64_t pid, const char *operation,
    uint64_t filter, const char *service)
{
	*arg = (struct sblookup_arg){ .verdict = (uint64_t)(uintptr_t)&verdict_cell, .pid = pid,
		.operation = (uint64_t)(uintptr_t)operation, .filter = filter,
		.service = (uint64_t)(uintptr_t)service };
}
/* One call that must keep the caller's answer (0, nothing written), and its check. */
static void keep(const char *name, uint64_t pid, const char *operation, uint64_t filter,
    const char *service)
{
	struct sblookup_arg arg;
	arg_init(&arg, pid, operation, filter, service);
	run_raw((user_addr_t)(uintptr_t)&arg);
	check_call(name, 0, VERDICT_SENTINEL);
}

static void run_default(void)
{
	struct sblookup_arg arg;
	struct sblookup_arg *heap;

	memset(svc_long, 'a', sizeof(svc_long) - 1); /* 79 characters: longer than the buffer */
	svc_long[sizeof(svc_long) - 1] = '\0';

	/* The one lookup the block refuses: dasd asking for the charging service. */
	arg_init(&arg, DASD_PID, op_lookup, FILTER, svc_charging);
	run_raw((user_addr_t)(uintptr_t)&arg);
	check_call("dasd's charging lookup is refused", 1, 1);

	/* Every other shape keeps the caller's answer: 0, and nothing written. */
	keep("another process is not refused", OTHER_PID, op_lookup, FILTER, svc_charging);
	keep("a pid nobody has is not refused", NOBODY_PID, op_lookup, FILTER, svc_charging);
	keep("dasdx is not dasd", DASDX_PID, op_lookup, FILTER, svc_charging);
	keep("das is not dasd", DAS_PID, op_lookup, FILTER, svc_charging);
	keep("service OSIntelligence", DASD_PID, op_lookup, FILTER, svc_intelligence);
	keep("service OSIntelligence.battery", DASD_PID, op_lookup, FILTER, svc_battery);
	keep("service OSIntelligence.charging2", DASD_PID, op_lookup, FILTER, svc_charging2);
	keep("operation mach-register", DASD_PID, "mach-register", FILTER, svc_charging);
	keep("operation mach-lookupx", DASD_PID, "mach-lookupx", FILTER, svc_charging);
	keep("empty operation", DASD_PID, "", FILTER, svc_charging);
	keep("filter 0", DASD_PID, op_lookup, 0, svc_charging);
	keep("filter 1", DASD_PID, op_lookup, 1, svc_charging);
	keep("filter 7", DASD_PID, op_lookup, 7, svc_charging);
	keep("filter 0xf0", DASD_PID, op_lookup, 0xf0, svc_charging);
	keep("unreadable service name", DASD_PID, op_lookup, FILTER, marked);
	keep("unreadable operation", DASD_PID, marked, FILTER, svc_charging);
	keep("service name too long", DASD_PID, op_lookup, FILTER, svc_long);

	/* Zero addresses and an unreadable argument keep the caller's answer too. */
	arg_init(&arg, DASD_PID, op_lookup, FILTER, svc_charging);
	arg.operation = 0;
	run_raw((user_addr_t)(uintptr_t)&arg);
	check_call("operation address 0", 0, VERDICT_SENTINEL);
	arg_init(&arg, DASD_PID, op_lookup, FILTER, svc_charging);
	arg.verdict = 0;
	run_raw((user_addr_t)(uintptr_t)&arg);
	check_call("verdict address 0", 0, VERDICT_SENTINEL);
	run_raw((user_addr_t)(uintptr_t)marked);
	check_call("unreadable argument", 0, VERDICT_SENTINEL);

	/* The boot argument turns the refusal off. */
	dtv_sb_lookup_enabled = 0;
	keep("dtvsblookup=0", DASD_PID, op_lookup, FILTER, svc_charging);
	dtv_sb_lookup_enabled = 1;

	/* The verdict cannot be written: the call keeps the caller's answer. */
	refused_cell = VERDICT_SENTINEL;
	arg_init(&arg, DASD_PID, op_lookup, FILTER, svc_charging);
	arg.verdict = (uint64_t)(uintptr_t)&refused_cell;
	run_raw((user_addr_t)(uintptr_t)&arg);
	check(last_ret == 0 && refused_cell == VERDICT_SENTINEL, "unwritable verdict",
	    "ret %d, cell %llu", last_ret, (unsigned long long)refused_cell);

	/* The pid is a 32-bit value in its word: the high half names no other process. */
	arg_init(&arg, 0xffffffff00000000ULL | DASD_PID, op_lookup, FILTER, svc_charging);
	run_raw((user_addr_t)(uintptr_t)&arg);
	check_call("pid sign-extended from 32 bits", 1, 1);

	/* The argument fills a malloc'd block exactly, so it ends where the block ends: a read
	 * past the 13th word crosses the end of the block and the sanitizer aborts the run. */
	heap = malloc(sizeof(*heap));
	arg_init(heap, DASD_PID, op_lookup, FILTER, svc_charging);
	run_raw((user_addr_t)(uintptr_t)heap);
	check_call("reads only the 13 words", 1, 1);
	free(heap);

	/* Many refusals have happened by now; the fake printf counted one message. */
	check(announcements == 1, "one message for many refusals",
	    "the fake printf counted %u announcements", announcements);
}

int main(void)
{
	run_default();
	printf("%u checks, %u failed\n", checks, failed);
	return failed != 0;
}
