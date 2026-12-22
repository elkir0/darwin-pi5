/* SPDX-License-Identifier: MIT */
/*
 * Host harness and fakes for the dtvapplesec= switch of ADR 0023: the kext table and
 * dtv_permissive_skip_kext_start() of osfmk/kern/dtv_permissive.c, and the start routines
 * of the Sandbox and Quarantine stand-ins (bsd/kern/amfi_static.c,
 * security/mac_dtv_quarantine.c) that must stand down when the bit of Apple's kext is set.
 * tests/test_applesec.py rebuilds the three files from the patches, cuts the pieces out
 * (in dtv_permissive.c the region from the DTV_APPLESEC_* defines to the closing brace of
 * dtv_permissive_skip_kext_start; in the stand-ins the policy conf, the start functions,
 * and the _MANUAL sysctl declarations of amfi_static.c) and writes them next to the
 * stand-in header dtv_applesec_standins.h, included here before the block; the test
 * builds the whole under the sanitizers.  One line per check, last "N checks, F failed".
 *
 * The fakes: PE_parse_boot_argn answers the harness's boot arguments, printf is the
 * harness's line classifier, mac_policy_register and sysctl_register_oid count their
 * calls, and the two mac_policy_ops the cut confs point at are dummies.  The stand-ins
 * never consult dtv_permissive_on(): the mask alone decides them, so their scenarios
 * run with the profile on.
 * SPDX-License-Identifier: MIT
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <dtv_applesec_standins.h>
#include <applesec_block.h>
#undef printf

/* The boot arguments the fake PE_parse_boot_argn answers. */
static bool arg_permissive_present;
static int arg_permissive_value;
static bool arg_applesec_present;
static unsigned int arg_applesec_value;

static void copy_arg(void *arg_ptr, int arg_len, const void *value, size_t value_len)
{
	size_t n = (size_t)arg_len < value_len ? (size_t)arg_len : value_len;

	memcpy(arg_ptr, value, n);
}

bool PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int arg_len)
{
	if (strcmp(arg_string, "dtv_permissive") == 0 && arg_permissive_present) {
		copy_arg(arg_ptr, arg_len, &arg_permissive_value, sizeof(arg_permissive_value));
		return true;
	}
	if (strcmp(arg_string, "dtvapplesec") == 0 && arg_applesec_present) {
		copy_arg(arg_ptr, arg_len, &arg_applesec_value, sizeof(arg_applesec_value));
		return true;
	}
	return false;
}

/* The pieces' printf (see the stand-in header's #define): classifies the lines, so the
 * checks can read what was printed.  It does not echo: the harness prints its own lines. */
static unsigned printed_lines;
static unsigned printed_applesec_lines;
static char last_printed[256];

int dtv_host_printf(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(last_printed, sizeof(last_printed), fmt, ap);
	va_end(ap);
	printed_lines++;
	if (strstr(last_printed, "dtvapplesec") != NULL)
		printed_applesec_lines++;
	return 0;
}

/* mac_policy_register, counted, with the conf of the last call remembered. */
static unsigned policy_registers;
static struct mac_policy_conf *last_registered_conf;

int mac_policy_register(struct mac_policy_conf *mpc, mac_policy_handle_t *handle, void *xd)
{
	(void)xd;
	policy_registers++;
	last_registered_conf = mpc;
	if (handle != NULL)
		*handle = (mac_policy_handle_t)policy_registers;
	return 0;
}

/* sysctl_register_oid, counted, in call order. */
static struct sysctl_oid *registered_oids[16];
static unsigned registered_oids_count;

int sysctl_register_oid(struct sysctl_oid *oidp)
{
	if (registered_oids_count < sizeof(registered_oids) / sizeof(registered_oids[0]))
		registered_oids[registered_oids_count] = oidp;
	registered_oids_count++;
	return 0;
}

int sysctl_handle_string(struct sysctl_oid *oidp, void *arg1, int64_t arg2, void *req)
{
	(void)oidp;
	(void)arg1;
	(void)arg2;
	(void)req;
	return 0;
}

/* The parent node security.mac, owned by the MAC framework on the Mac. */
struct sysctl_oid sysctl__security_mac;

/* The ops the two cut policy confs point at: dummies, their wiring is not under test. */
static int dtv_host_dummy_syscall(struct proc *p, int call, uint64_t arg)
{
	(void)p;
	(void)call;
	(void)arg;
	return 0;
}

const struct mac_policy_ops amfi_static_sandbox_mac_ops = { dtv_host_dummy_syscall };
const struct mac_policy_ops dtv_quarantine_mac_ops = { dtv_host_dummy_syscall };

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

/* The seven kexts of the table and the bit that lets each start, as ADR 0023 defines
 * them; the checks hold the kernel's table to this list. */
static const struct {
	const char *identifier;
	unsigned int bit;
} expected_kexts[] = {
	{ "com.apple.kec.corecrypto", 0x1u },
	{ "com.apple.security.AppleImage4", 0x2u },
	{ "com.apple.driver.AppleMobileFileIntegrity", 0x8u },
	{ "com.apple.security.sandbox", 0x10u },
	{ "com.apple.security.quarantine", 0x20u },
	{ "com.apple.iokit.EndpointSecurity", 0x40u },
	{ "com.apple.AppleSystemPolicy", 0x80u },
};
#define N_EXPECTED (sizeof(expected_kexts) / sizeof(expected_kexts[0]))

static const char unknown_kext[] = "com.example.kext.not.in.the.table";

static const unsigned int masks[] = { 0x00, 0x08, 0x10, 0x20, 0x30, 0x3f, 0x40, 0x80, 0xff };
#define N_MASKS (sizeof(masks) / sizeof(masks[0]))

/* The kernel state the cut region keeps between calls, back to unread.  The region's
 * statics are visible here because the block is included into this file. */
static void reset_kernel_state(void)
{
	size_t i;

	dtv_permissive_state = 0;
	dtv_applesec_state = 0;
	dtv_applesec_mask = 0;
	for (i = 0; i < sizeof(dtv_permissive_kexts) / sizeof(dtv_permissive_kexts[0]); i++)
		dtv_permissive_kexts[i].announced = 0;
}

/* permissive: 1 the profile is on, 0 dtv_permissive=0, -1 the argument is absent.
 * The mask is passed as the boot argument only when non-zero: 0 is the default boot. */
static void set_boot_args(int permissive, unsigned int applesec_mask)
{
	arg_permissive_present = permissive >= 0;
	arg_permissive_value = permissive > 0 ? 1 : 0;
	arg_applesec_present = applesec_mask != 0;
	arg_applesec_value = applesec_mask;
}

/* The table itself: seven rows, the seven kexts of ADR 0023, each with its own bit. */
static void check_table(void)
{
	size_t rows = sizeof(dtv_permissive_kexts) / sizeof(dtv_permissive_kexts[0]);
	size_t i, j;
	char name[128];

	check(rows == N_EXPECTED, "the table has seven rows", "rows %zu", rows);
	for (i = 0; i < N_EXPECTED; i++) {
		const struct dtv_permissive_kext *row = NULL;

		for (j = 0; j < rows; j++)
			if (strcmp(dtv_permissive_kexts[j].identifier,
				    expected_kexts[i].identifier) == 0)
				row = &dtv_permissive_kexts[j];
		snprintf(name, sizeof(name), "the table row of %s carries bit 0x%x",
		    expected_kexts[i].identifier, expected_kexts[i].bit);
		check(row != NULL && row->applesec_bit == expected_kexts[i].bit, name,
		    "bit 0x%x", row != NULL ? row->applesec_bit : 0);
	}
	for (j = 0; j < rows; j++) {
		bool known = false;

		for (i = 0; i < N_EXPECTED; i++)
			if (strcmp(dtv_permissive_kexts[j].identifier,
				    expected_kexts[i].identifier) == 0)
				known = true;
		snprintf(name, sizeof(name), "the table row %s is one of the seven kexts",
		    dtv_permissive_kexts[j].identifier);
		check(known, name, "unknown row");
	}
}

/* The two sysctls of the Sandbox stand-in, as the cut _MANUAL declarations leave them:
 * the sentinel under the sandbox node, under security.mac, a string with the value. */
static void check_sysctl_declarations(void)
{
	check(sysctl__security_mac_sandbox.oid_parent == &sysctl__security_mac,
	    "the sandbox node hangs under security.mac", "parent %p",
	    (void *)sysctl__security_mac_sandbox.oid_parent);
	check(strcmp(sysctl__security_mac_sandbox.oid_name, "sandbox") == 0,
	    "the sandbox node is named sandbox", "name %s",
	    sysctl__security_mac_sandbox.oid_name);
	check(sysctl__security_mac_sandbox_sentinel.oid_parent ==
	    &sysctl__security_mac_sandbox,
	    "the sentinel hangs under the sandbox node, parent before child", "parent %p",
	    (void *)sysctl__security_mac_sandbox_sentinel.oid_parent);
	check(strcmp(sysctl__security_mac_sandbox_sentinel.oid_name, "sentinel") == 0,
	    "the sentinel is named sentinel", "name %s",
	    sysctl__security_mac_sandbox_sentinel.oid_name);
	check((unsigned int)sysctl__security_mac_sandbox_sentinel.oid_kind & CTLTYPE_STRING,
	    "the sentinel is a string sysctl", "kind 0x%x",
	    (unsigned int)sysctl__security_mac_sandbox_sentinel.oid_kind);
	check(sysctl__security_mac_sandbox_sentinel.oid_arg1 == (void *)dtv_sandbox_sentinel,
	    "the sentinel's value is the stand-in's string", "arg1 %p",
	    sysctl__security_mac_sandbox_sentinel.oid_arg1);
}

/* With the profile on, each kext of the table is skipped exactly when its bit is clear,
 * and a kext not in the table is never skipped. */
static void check_skip_matrix(void)
{
	size_t m, i;
	char name[160];

	for (m = 0; m < N_MASKS; m++) {
		unsigned int mask = masks[m];

		reset_kernel_state();
		set_boot_args(1, mask);
		for (i = 0; i < N_EXPECTED; i++) {
			int want = (mask & expected_kexts[i].bit) != 0 ? 0 : 1;
			int first = dtv_permissive_skip_kext_start(expected_kexts[i].identifier);
			int second = dtv_permissive_skip_kext_start(expected_kexts[i].identifier);

			snprintf(name, sizeof(name),
			    "mask 0x%02x: %s is skipped exactly when its bit is clear", mask,
			    expected_kexts[i].identifier);
			check(first == want && second == want, name, "got %d then %d, want %d",
			    first, second, want);
		}
		{
			int u1 = dtv_permissive_skip_kext_start(unknown_kext);
			int u2 = dtv_permissive_skip_kext_start(unknown_kext);

			snprintf(name, sizeof(name),
			    "mask 0x%02x: a kext not in the table is never skipped", mask);
			check(u1 == 0 && u2 == 0, name, "got %d then %d", u1, u2);
		}
		{
			int null_skip = dtv_permissive_skip_kext_start(NULL);

			snprintf(name, sizeof(name),
			    "mask 0x%02x: a null identifier is not skipped", mask);
			check(null_skip == 0, name, "got %d", null_skip);
		}
	}
}

/* With the profile off, what the code does: the mask is still read, but no kext start
 * is skipped, whatever the mask says. */
static void check_permissive_off(void)
{
	size_t m, i;
	char name[160];

	for (m = 0; m < N_MASKS; m++) {
		unsigned int mask = masks[m];
		int on;

		reset_kernel_state();
		set_boot_args(0, mask);
		on = dtv_permissive_on();
		snprintf(name, sizeof(name), "permissive off, mask 0x%02x: the profile is off",
		    mask);
		check(on == 0, name, "got %d", on);
		snprintf(name, sizeof(name),
		    "permissive off, mask 0x%02x: the mask is still read", mask);
		check(dtv_applesec() == mask, name, "got 0x%x", dtv_applesec());
		for (i = 0; i < N_EXPECTED; i++) {
			int skip = dtv_permissive_skip_kext_start(expected_kexts[i].identifier);

			snprintf(name, sizeof(name),
			    "permissive off, mask 0x%02x: %s is not skipped", mask,
			    expected_kexts[i].identifier);
			check(skip == 0, name, "got %d", skip);
		}
		snprintf(name, sizeof(name),
		    "permissive off, mask 0x%02x: a kext not in the table is not skipped",
		    mask);
		check(dtv_permissive_skip_kext_start(unknown_kext) == 0, name, "got %d",
		    dtv_permissive_skip_kext_start(unknown_kext));
		snprintf(name, sizeof(name),
		    "permissive off, mask 0x%02x: a null identifier is not skipped", mask);
		check(dtv_permissive_skip_kext_start(NULL) == 0, name, "got %d",
		    dtv_permissive_skip_kext_start(NULL));
	}
	/* The argument absent altogether answers the same. */
	reset_kernel_state();
	set_boot_args(-1, 0x3f);
	check(dtv_permissive_on() == 0, "permissive absent: the profile is off", "got %d",
	    dtv_permissive_on());
	for (i = 0; i < N_EXPECTED; i++) {
		int skip = dtv_permissive_skip_kext_start(expected_kexts[i].identifier);

		snprintf(name, sizeof(name), "permissive absent: %s is not skipped",
		    expected_kexts[i].identifier);
		check(skip == 0, name, "got %d", skip);
	}
	check(dtv_permissive_skip_kext_start(unknown_kext) == 0,
	    "permissive absent: a kext not in the table is not skipped", "got %d",
	    dtv_permissive_skip_kext_start(unknown_kext));
}

/* One stand-in start routine over the masks: registers exactly once when its bit is
 * clear, not at all when set, and then prints one line that names dtvapplesec. */
static void check_policy_start(void (*start)(void), struct mac_policy_conf *conf,
    const char *policy_name, unsigned int bit)
{
	size_t m;
	char name[160];

	for (m = 0; m < N_MASKS; m++) {
		unsigned int mask = masks[m];
		bool bit_set = (mask & bit) != 0;
		unsigned p0, l0, a0;

		reset_kernel_state();
		set_boot_args(1, mask);
		(void)dtv_applesec(); /* read the mask first: its own line is not counted */
		p0 = policy_registers;
		l0 = printed_lines;
		a0 = printed_applesec_lines;
		start();
		if (bit_set) {
			snprintf(name, sizeof(name),
			    "mask 0x%02x: the %s stand-in does not register with its bit set",
			    mask, policy_name);
			check(policy_registers - p0 == 0, name, "registered %u times",
			    policy_registers - p0);
			snprintf(name, sizeof(name),
			    "mask 0x%02x: the %s stand-down prints one line naming dtvapplesec",
			    mask, policy_name);
			check(printed_applesec_lines - a0 == 1 && printed_lines - l0 == 1 &&
			    strstr(last_printed, "dtvapplesec") != NULL, name,
			    "lines %u, dtvapplesec lines %u, last \"%s\"",
			    printed_lines - l0, printed_applesec_lines - a0, last_printed);
		} else {
			const char *got = last_registered_conf != NULL &&
			    last_registered_conf->mpc_name != NULL
			    ? last_registered_conf->mpc_name
			    : "(none)";

			snprintf(name, sizeof(name),
			    "mask 0x%02x: the %s stand-in registers its policy exactly once",
			    mask, policy_name);
			check(policy_registers - p0 == 1, name, "registered %u times",
			    policy_registers - p0);
			snprintf(name, sizeof(name),
			    "mask 0x%02x: the registered policy is the stand-in's, named %s",
			    mask, policy_name);
			check(last_registered_conf == conf && strcmp(got, policy_name) == 0,
			    name, "conf %p, name %s", (void *)last_registered_conf, got);
			snprintf(name, sizeof(name),
			    "mask 0x%02x: the %s registration prints no dtvapplesec line", mask,
			    policy_name);
			check(printed_applesec_lines - a0 == 0, name, "dtvapplesec lines %u",
			    printed_applesec_lines - a0);
		}
	}
}

/* The Sandbox stand-in's two sysctls: registered exactly when bit 0x10 is clear,
 * the sandbox node first, then the sentinel (parent before child). */
static void check_sandbox_sysctls(void)
{
	size_t m;
	char name[160];

	for (m = 0; m < N_MASKS; m++) {
		unsigned int mask = masks[m];
		bool bit_set = (mask & 0x10u) != 0;
		unsigned r0;

		reset_kernel_state();
		set_boot_args(1, mask);
		r0 = registered_oids_count;
		dtv_sandbox_sentinel_start();
		if (bit_set) {
			snprintf(name, sizeof(name),
			    "mask 0x%02x: no sysctl is registered with bit 0x10 set", mask);
			check(registered_oids_count - r0 == 0, name, "registered %u",
			    registered_oids_count - r0);
		} else {
			snprintf(name, sizeof(name),
			    "mask 0x%02x: the sysctls are registered, sandbox then sentinel",
			    mask);
			check(registered_oids_count - r0 == 2 &&
			    registered_oids[r0] == &sysctl__security_mac_sandbox &&
			    registered_oids[r0 + 1] == &sysctl__security_mac_sandbox_sentinel,
			    name, "registered %u, first %p, second %p",
			    registered_oids_count - r0, (void *)registered_oids[r0],
			    (void *)registered_oids[r0 + 1]);
		}
	}
}

int main(void)
{
	check_table();
	check_sysctl_declarations();
	check_skip_matrix();
	check_permissive_off();
	check_policy_start(dtv_sandbox_policy_start, &dtv_sandbox_conf, "Sandbox", 0x10u);
	check_sandbox_sysctls();
	check_policy_start(dtv_quarantine_policy_start, &dtv_quarantine_conf, "Quarantine",
	    0x20u);
	printf("%u checks, %u failed\n", checks, failed);
	return failed != 0;
}
