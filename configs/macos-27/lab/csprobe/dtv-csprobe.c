/*
 * dtv-csprobe: a lab probe of the macOS 27 root (configs/macos-27/lab, read-only).  For each process named on
 * the command line, it asks the kernel what libxpc asks when a server checks a client's entitlement
 * (xpc_connection_copy_entitlement_value -> csops_audittoken, operation 16, the DER blob, on macOS 27):
 * the code-signing flags (CS_OPS_STATUS), the XML entitlements (CS_OPS_ENTITLEMENTS_BLOB, 7) and the DER
 * entitlements (CS_OPS_DER_ENTITLEMENTS_BLOB, 16), each with its errno and the length of the blob returned.
 * One line per question, tagged "dtv csprobe", on stdout.  Built by build.sh, signed ad hoc.
 */
#include <errno.h>
#include <libproc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

/* <sys/codesign.h> is not in the public SDK: the system call and the operations, as xnu declares them. */
int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);

#define CS_OPS_STATUS                   0
#define CS_OPS_ENTITLEMENTS_BLOB        7
#define CS_OPS_DER_ENTITLEMENTS_BLOB    16

/* A blob of the code signature: magic and length, big-endian, then the bytes. */
struct blob_header {
	uint32_t        magic;
	uint32_t        length;
};

static void
ask_blob(const char *name, pid_t pid, unsigned int op, const char *what)
{
	struct blob_header      header = { 0, 0 };
	uint32_t                length;
	uint8_t                *buffer;
	int                     rc;

	/* first the header alone: the kernel answers ERANGE and the length when the buffer is short */
	rc = csops(pid, op, &header, sizeof(header));
	length = ntohl(header.length);
	printf("dtv csprobe %s[%d] %s: header rc %d errno %d magic 0x%08x length %u\n", name, pid, what, rc,
	    rc == 0 ? 0 : errno, ntohl(header.magic), length);
	if (length <= sizeof(header) || length > (1u << 20)) {
		return;
	}
	buffer = calloc(1, length);
	if (buffer == NULL) {
		return;
	}
	rc = csops(pid, op, buffer, length);
	printf("dtv csprobe %s[%d] %s: blob rc %d errno %d first bytes %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
	    name, pid, what, rc, rc == 0 ? 0 : errno, buffer[0], buffer[1], buffer[2], buffer[3], buffer[4],
	    buffer[5], buffer[6], buffer[7], buffer[8], buffer[9], buffer[10], buffer[11]);
	free(buffer);
}

static void
probe(const char *name, pid_t pid)
{
	uint32_t        flags = 0;
	int             rc;

	rc = csops(pid, CS_OPS_STATUS, &flags, sizeof(flags));
	printf("dtv csprobe %s[%d] status: rc %d errno %d flags 0x%08x\n", name, pid, rc, rc == 0 ? 0 : errno, flags);
	ask_blob(name, pid, CS_OPS_ENTITLEMENTS_BLOB, "xml");
	ask_blob(name, pid, CS_OPS_DER_ENTITLEMENTS_BLOB, "der");
}

int
main(int argc, char *argv[])
{
	pid_t   pids[4096];
	int     bytes;
	int     count;
	int     found;

	probe("self", getpid());
	bytes = proc_listallpids(pids, (int)sizeof(pids));
	count = (bytes > 0) ? bytes : 0;
	for (int arg = 1; arg < argc; arg++) {
		found = 0;
		for (int i = 0; i < count; i++) {
			char    name[2 * MAXCOMLEN + 1] = { 0 };

			if (pids[i] <= 0 || proc_name(pids[i], name, sizeof(name)) <= 0) {
				continue;
			}
			if (strcmp(name, argv[arg]) == 0) {
				probe(name, pids[i]);
				found = 1;
			}
		}
		if (!found) {
			printf("dtv csprobe %s: no such process\n", argv[arg]);
		}
	}
	return 0;
}
