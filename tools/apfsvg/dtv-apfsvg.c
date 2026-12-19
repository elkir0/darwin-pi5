/*
 * dtv-apfsvg — read and write an APFS volume's role, and group volumes, through
 * AppleAPFSUserClient.
 *
 * Upstream: cam396/ProjectMalum fbeba67 malum-xlate/apfs_grow.c
 * MIT
 *
 * The tool is built on the host with `clang -arch arm64` and copied into an arm64 macOS 27
 * guest, where it runs as root: the ABI is the guest's.  No IOKit header exists at build time,
 * so IOKit.framework is opened with dlopen and its entry points are looked up with dlsym, as the
 * upstream source does; libSystem's few functions are declared here for the same reason.
 *
 * Three methods of the container's user client, by selector:
 *
 *   9   methodVolumeRole, in { uint32 volume_index; uint16 is_set; uint16 new_role },
 *       out { uint16 old_role }.  With is_set = 0 it reads the role of one volume; with
 *       is_set = 1 it writes new_role into that volume and reports the role it replaced.
 *   41  methodContainerVolumeGroupAdd, in { uint8 count at offset 0, then one byte per volume
 *       index from offset 8 }, out { uint8 uuid[16] }, the new volume group's UUID.
 *
 * Roles are APFS's (fs/apfs/apfs_format.h, in third_party/refs/oosexgang__hakios-xnu-kernel):
 * 1 is System, Recovery is 4, VM 8, Preboot 0x10, Installer 0x20, and from APFS_VOLUME_ENUM_SHIFT
 * = 6 up Data is 0x40, Baseband 0x80, Update 0xc0, xART 0x100, Hardware 0x140, Backup 0x180 --
 * 1 and 0x40 are the pair macOS groups.
 *
 * Every line goes to stdout, errors and usage included, as the upstream source prints them: the
 * lab reads stdout for the role (the line `old_role=<n>`, the expression Project Malum's
 * group_system_data parses) and for the group's UUID.
 *
 * Exit codes, one per failure:
 *   0   the call succeeded
 *   1   IOKit.framework, or one of its entry points, is missing
 *   2   the BSD name matches no IOService
 *   3   no AppleAPFSContainer below or above that IOService
 *   4   IOServiceOpen of the container was refused
 *   5   the user client refused the call (a non-zero kern_return_t)
 *   64  the command line is not one of the three commands, or names a volume index or a role
 *       that is not one
 */
#include <stddef.h>
#include <stdint.h>

/* libSystem, declared here: the tool is built with no SDK header beside IOKit.framework's. */
extern void *dlopen(const char *path, int mode);
extern void *dlsym(void *handle, const char *symbol);
extern const char *dlerror(void);
extern int printf(const char *format, ...);
extern int snprintf(char *buffer, size_t size, const char *format, ...);
extern int strcmp(const char *left, const char *right);
extern int strncmp(const char *left, const char *right, size_t length);

#define RTLD_NOW 0x2

/* The Mach and IOKit types the entry points below take, as IOKit.framework exports them. */
typedef uint32_t mach_port_t;
typedef uint32_t io_object_t;
typedef uint32_t io_connect_t;
typedef uint32_t io_iterator_t;
typedef int kern_return_t;
typedef void *CFMutableDictionaryRef;
typedef void *CFDictionaryRef;

/* The task port of the process, a variable libSystem exports. */
extern mach_port_t mach_task_self_;

/* The IOKit entry points used, looked up in the framework at start. */
typedef CFMutableDictionaryRef (*bsd_name_matching_fn)(mach_port_t, uint32_t, const char *);
typedef io_object_t (*service_get_matching_fn)(mach_port_t, CFDictionaryRef);
typedef kern_return_t (*registry_parent_fn)(io_object_t, const char *, io_object_t *);
typedef kern_return_t (*child_iterator_fn)(io_object_t, const char *, io_iterator_t *);
typedef io_object_t (*iterator_next_fn)(io_iterator_t);
typedef kern_return_t (*service_open_fn)(io_object_t, mach_port_t, uint32_t, io_object_t *);
typedef kern_return_t (*connect_call_struct_fn)(io_connect_t, uint32_t, const void *, size_t,
						void *, size_t *);
typedef kern_return_t (*service_close_fn)(io_object_t);
typedef kern_return_t (*object_release_fn)(io_object_t);
typedef kern_return_t (*object_retain_fn)(io_object_t);
typedef kern_return_t (*object_get_class_fn)(io_object_t, char *);

struct iokit {
	void *framework;
	bsd_name_matching_fn bsd_name_matching;
	service_get_matching_fn service_get_matching;
	registry_parent_fn registry_parent;
	child_iterator_fn child_iterator;
	iterator_next_fn iterator_next;
	service_open_fn service_open;
	connect_call_struct_fn call_struct_method;
	service_close_fn service_close;
	object_release_fn object_release;
	object_retain_fn object_retain;
	object_get_class_fn object_get_class;
};

/* The input structure of methodVolumeRole, and the role it reports. */
struct volume_role_input {
	uint32_t volume_index;
	uint16_t is_set;
	uint16_t new_role;
};

_Static_assert(sizeof(struct volume_role_input) == 8, "methodVolumeRole takes 8 bytes");

enum {
	EXIT_OK = 0,
	EXIT_IOKIT = 1,
	EXIT_DISK = 2,
	EXIT_CONTAINER = 3,
	EXIT_OPEN = 4,
	EXIT_REFUSED = 5,
	EXIT_USAGE = 64
};

/* Selectors of AppleAPFSUserClient, from AppleAPFSContainer's method table. */
enum { SELECTOR_VOLUME_ROLE = 9, SELECTOR_CONTAINER_VOLUME_GROUP_ADD = 41 };

/* A volume carries its container as its parent, a container's media carries it as its child: walk
 * a bounded way, up and one level down. */
#define PARENT_DEPTH 8
#define CHILD_DEPTH 1
#define CLASS_CAPACITY 128
/* methodContainerVolumeGroupAdd: at most 16 indexes, the count first, the indexes from offset 8. */
#define MAX_GROUP_INDEXES 16
#define GROUP_INPUT_CAPACITY 32
#define GROUP_OUTPUT_CAPACITY 16
#define UUID_TEXT_CAPACITY 37

static void *symbol(struct iokit *kit, const char *name)
{
	void *address = dlsym(kit->framework, name);

	if (address == NULL)
		printf("dtv-apfsvg: IOKit.framework has no %s: %s\n", name, dlerror());
	return address;
}

static int iokit_load(struct iokit *kit)
{
	static const char *const path = "/System/Library/Frameworks/IOKit.framework/IOKit";

	kit->framework = dlopen(path, RTLD_NOW);
	if (kit->framework == NULL) {
		printf("dtv-apfsvg: dlopen %s failed: %s\n", path, dlerror());
		return EXIT_IOKIT;
	}
	kit->bsd_name_matching = (bsd_name_matching_fn)symbol(kit, "IOBSDNameMatching");
	kit->service_get_matching =
	    (service_get_matching_fn)symbol(kit, "IOServiceGetMatchingService");
	kit->registry_parent = (registry_parent_fn)symbol(kit, "IORegistryEntryGetParentEntry");
	kit->child_iterator = (child_iterator_fn)symbol(kit, "IORegistryEntryGetChildIterator");
	kit->iterator_next = (iterator_next_fn)symbol(kit, "IOIteratorNext");
	kit->service_open = (service_open_fn)symbol(kit, "IOServiceOpen");
	kit->call_struct_method = (connect_call_struct_fn)symbol(kit, "IOConnectCallStructMethod");
	kit->service_close = (service_close_fn)symbol(kit, "IOServiceClose");
	kit->object_release = (object_release_fn)symbol(kit, "IOObjectRelease");
	kit->object_retain = (object_retain_fn)symbol(kit, "IOObjectRetain");
	kit->object_get_class = (object_get_class_fn)symbol(kit, "IOObjectGetClass");
	if (kit->bsd_name_matching == NULL || kit->service_get_matching == NULL ||
	    kit->registry_parent == NULL || kit->child_iterator == NULL ||
	    kit->iterator_next == NULL || kit->service_open == NULL ||
	    kit->call_struct_method == NULL || kit->service_close == NULL ||
	    kit->object_release == NULL || kit->object_retain == NULL ||
	    kit->object_get_class == NULL)
		return EXIT_IOKIT;
	return EXIT_OK;
}

/* The BSD name of a container or of one of its volumes, without a /dev/ prefix. */
static const char *bsd_name(const char *argument)
{
	return strncmp(argument, "/dev/", 5) == 0 ? argument + 5 : argument;
}

/* The AppleAPFSContainer that `entry` is or carries, `depth` levels of children down, retained:
 * the caller releases what comes back.  macOS 27 registers a container's media and the container
 * as AppleAPFSContainerScheme -> AppleAPFSMedia -> AppleAPFSContainer, so the BSD name of a
 * container (`disk24`) matches the media, and the container is the media's child. */
static io_object_t container_below(struct iokit *kit, io_object_t entry, int depth)
{
	char class_name[CLASS_CAPACITY] = {0};
	io_iterator_t children = 0;
	io_object_t found = 0;
	io_object_t child;

	kit->object_get_class(entry, class_name);
	class_name[CLASS_CAPACITY - 1] = '\0';
	if (strcmp(class_name, "AppleAPFSContainer") == 0) {
		kit->object_retain(entry);
		return entry;
	}
	if (depth <= 0)
		return 0;
	if (kit->child_iterator(entry, "IOService", &children) != 0 || children == 0)
		return 0;
	while ((child = kit->iterator_next(children)) != 0) {
		if (found == 0)
			found = container_below(kit, child, depth - 1);
		kit->object_release(child);
	}
	kit->object_release(children);
	return found;
}

/* The AppleAPFSContainer of a BSD name, whichever part of the container the name is: the
 * container's own media, a volume of it, a snapshot of that volume.  Retained, for the caller to
 * release. */
static int find_container(struct iokit *kit, const char *disk, io_object_t *container)
{
	io_object_t current = kit->service_get_matching(0, kit->bsd_name_matching(0, 0, disk));

	if (current == 0) {
		printf("dtv-apfsvg: no IOService carries the BSD name %s\n", disk);
		return EXIT_DISK;
	}
	for (int depth = 0; depth < PARENT_DEPTH; depth++) {
		char class_name[CLASS_CAPACITY] = {0};
		io_object_t parent = 0;

		kit->object_get_class(current, class_name);
		class_name[CLASS_CAPACITY - 1] = '\0';
		printf("dtv-apfsvg: depth %d: %s\n", depth, class_name);
		*container = container_below(kit, current, CHILD_DEPTH);
		if (*container != 0) {
			kit->object_release(current);
			return EXIT_OK;
		}
		if (kit->registry_parent(current, "IOService", &parent) != 0 || parent == 0) {
			kit->object_release(current);
			current = 0;
			break;
		}
		kit->object_release(current);
		current = parent;
	}
	if (current != 0)
		kit->object_release(current);
	printf("dtv-apfsvg: no AppleAPFSContainer below or above %s\n", disk);
	return EXIT_CONTAINER;
}

/* A user client of the AppleAPFSContainer of a BSD name, opened, for the caller to close. */
static int open_user_client(struct iokit *kit, const char *argument, io_object_t *connection)
{
	const char *disk = bsd_name(argument);
	io_object_t container = 0;
	io_object_t client = 0;
	kern_return_t kr;
	int code = find_container(kit, disk, &container);

	if (code != EXIT_OK)
		return code;
	kr = kit->service_open(container, mach_task_self_, 0, &client);
	kit->object_release(container);
	if (kr != 0) {
		printf("dtv-apfsvg: IOServiceOpen of the container refused: 0x%x\n", (unsigned)kr);
		return EXIT_OPEN;
	}
	*connection = client;
	return EXIT_OK;
}

/* A decimal number of the command line, digits only: 0 when it is not one. */
static int parse_u32(const char *text, uint32_t *value)
{
	uint32_t parsed = 0;

	if (text == NULL || *text == '\0')
		return 0;
	for (const char *digit = text; *digit != '\0'; digit++) {
		uint32_t add;

		if (*digit < '0' || *digit > '9')
			return 0;
		add = (uint32_t)(*digit - '0');
		if (parsed > (UINT32_MAX - add) / 10)
			return 0;
		parsed = parsed * 10 + add;
	}
	*value = parsed;
	return 1;
}

/* The role of a setrole command line: decimal, or hexadecimal behind 0x, at most 0xFFFF. */
static int parse_role(const char *text, uint16_t *role)
{
	uint32_t base = 10;
	uint32_t parsed = 0;

	if (text == NULL)
		return 0;
	if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
		base = 16;
		text += 2;
	}
	if (*text == '\0')
		return 0;
	for (; *text != '\0'; text++) {
		uint32_t digit;

		if (*text >= '0' && *text <= '9')
			digit = (uint32_t)(*text - '0');
		else if (base == 16 && *text >= 'a' && *text <= 'f')
			digit = (uint32_t)(*text - 'a') + 10;
		else if (base == 16 && *text >= 'A' && *text <= 'F')
			digit = (uint32_t)(*text - 'A') + 10;
		else
			return 0;
		if (parsed > (UINT16_MAX - digit) / base)
			return 0;
		parsed = parsed * base + digit;
	}
	*role = (uint16_t)parsed;
	return 1;
}

/* The name APFS gives a role, for the readable lines only: the number is the answer.  The values
 * are apfs_format.h's, its APFS_VOLUME_ENUM_SHIFT of 6 from Data up. */
static const char *role_name(uint16_t role)
{
	static const struct {
		uint16_t role;
		const char *name;
	} names[] = {
	    {0x0000, "none"},	  {0x0001, "System"},  {0x0002, "User"},      {0x0004, "Recovery"},
	    {0x0008, "VM"},	  {0x0010, "Preboot"}, {0x0020, "Installer"}, {0x0040, "Data"},
	    {0x0080, "Baseband"}, {0x00c0, "Update"},  {0x0100, "xART"},      {0x0140, "Hardware"},
	    {0x0180, "Backup"},
	};

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if (names[i].role == role)
			return names[i].name;
	return "a role APFS does not name";
}

/* 16 bytes as the canonical UUID text, 8-4-4-4-12, upper case, as uuid_parse expects. */
static void format_uuid(char *text, const uint8_t uuid[GROUP_OUTPUT_CAPACITY])
{
	snprintf(text, UUID_TEXT_CAPACITY,
		 "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
		 (unsigned)uuid[0], (unsigned)uuid[1], (unsigned)uuid[2], (unsigned)uuid[3],
		 (unsigned)uuid[4], (unsigned)uuid[5], (unsigned)uuid[6], (unsigned)uuid[7],
		 (unsigned)uuid[8], (unsigned)uuid[9], (unsigned)uuid[10], (unsigned)uuid[11],
		 (unsigned)uuid[12], (unsigned)uuid[13], (unsigned)uuid[14], (unsigned)uuid[15]);
}

/* The volume indexes of a vgadd command line, as one readable list: "0", "0, 1". */
static void format_indexes(char *text, size_t size, const uint8_t *indexes, int count)
{
	size_t used = 0;

	text[0] = '\0';
	for (int i = 0; i < count; i++) {
		int written = snprintf(text + used, size - used, "%s%u", i == 0 ? "" : ", ",
				       (unsigned)indexes[i]);

		if (written < 0 || (size_t)written >= size - used)
			return;
		used += (size_t)written;
	}
}

static int usage(const char *problem)
{
	printf("dtv-apfsvg: %s\n", problem);
	printf("usage: dtv-apfsvg getrole DISK INDEX\n");
	printf("       dtv-apfsvg setrole DISK INDEX ROLE\n");
	printf("       dtv-apfsvg vgadd DISK INDEX...\n");
	printf("\n");
	printf(
	    "  getrole  read the APFS role of volume INDEX of DISK: 1 is System, 64 (0x40) is\n");
	printf("           Data.  It prints the role on a line of its own, `old_role=<n>`.\n");
	printf("  setrole  write ROLE, decimal or 0x hexadecimal and at most 0xFFFF, into that\n");
	printf("           volume, and print the role it replaced as `old_role=<n>` and the "
	       "change:\n");
	printf("           1 System, 4 Recovery, 8 VM, 0x10 Preboot, 0x20 Installer, 0x40 Data,\n");
	printf(
	    "           0x80 Baseband, 0xc0 Update, 0x100 xART, 0x140 Hardware, 0x180 Backup.\n");
	printf("  vgadd    put the volumes DISK INDEX... into one APFS volume group, at most %d\n",
	       MAX_GROUP_INDEXES);
	printf(
	    "           of them, and print the group's UUID on a line of its own, `uuid=<u>`.\n");
	printf("\n");
	printf(
	    "  DISK is a BSD name, the container's or one of its volumes' (disk24, disk24s1);\n");
	printf("  the container is found around it.  Root is needed to talk to its user client.\n");
	printf("  Exit codes: %d usage, %d IOKit, %d no such disk, %d no APFS container around,\n",
	       EXIT_USAGE, EXIT_IOKIT, EXIT_DISK, EXIT_CONTAINER);
	printf("  %d IOServiceOpen refused, %d call refused.\n", EXIT_OPEN, EXIT_REFUSED);
	return EXIT_USAGE;
}

/* getrole DISK INDEX: methodVolumeRole with is_set = 0, and the role it reads. */
static int command_getrole(struct iokit *kit, const char *argument, const char *index_text)
{
	struct volume_role_input input;
	uint16_t old_role = 0;
	size_t output_size = sizeof(old_role);
	uint32_t index = 0;
	io_object_t connection = 0;
	kern_return_t kr;
	int code;

	if (!parse_u32(index_text, &index))
		return usage("the volume index must be a decimal number");
	input.volume_index = index;
	input.is_set = 0;
	input.new_role = 0;
	code = open_user_client(kit, argument, &connection);
	if (code != EXIT_OK)
		return code;
	kr = kit->call_struct_method(connection, SELECTOR_VOLUME_ROLE, &input, sizeof(input),
				     &old_role, &output_size);
	kit->service_close(connection);
	printf("dtv-apfsvg: VolumeRole(volume_index=%u is_set=0 new_role=0) kr=0x%x\n",
	       (unsigned)input.volume_index, (unsigned)kr);
	if (kr != 0)
		return EXIT_REFUSED;
	printf("old_role=%u\n", (unsigned)old_role);
	printf("dtv-apfsvg: volume %u of %s has role 0x%x (%s)\n", (unsigned)index,
	       bsd_name(argument), (unsigned)old_role, role_name(old_role));
	return EXIT_OK;
}

/* setrole DISK INDEX ROLE: methodVolumeRole with is_set = 1, and the role it writes. */
static int command_setrole(struct iokit *kit, const char *argument, const char *index_text,
			   const char *role_text)
{
	struct volume_role_input input;
	uint16_t old_role = 0;
	size_t output_size = sizeof(old_role);
	uint32_t index = 0;
	io_object_t connection = 0;
	kern_return_t kr;
	int code;

	if (!parse_u32(index_text, &index))
		return usage("the volume index must be a decimal number");
	input.volume_index = index;
	input.is_set = 1;
	if (!parse_role(role_text, &input.new_role))
		return usage("the role must be a decimal or 0x hexadecimal number, at most 0xFFFF");
	code = open_user_client(kit, argument, &connection);
	if (code != EXIT_OK)
		return code;
	kr = kit->call_struct_method(connection, SELECTOR_VOLUME_ROLE, &input, sizeof(input),
				     &old_role, &output_size);
	kit->service_close(connection);
	printf("dtv-apfsvg: VolumeRole(volume_index=%u is_set=1 new_role=0x%x) kr=0x%x\n",
	       (unsigned)input.volume_index, (unsigned)input.new_role, (unsigned)kr);
	if (kr != 0)
		return EXIT_REFUSED;
	printf("old_role=%u\n", (unsigned)old_role);
	printf("dtv-apfsvg: volume %u of %s: role 0x%x -> 0x%x (%s -> %s)\n", (unsigned)index,
	       bsd_name(argument), (unsigned)old_role, (unsigned)input.new_role,
	       role_name(old_role), role_name(input.new_role));
	return EXIT_OK;
}

/* vgadd DISK INDEX...: methodContainerVolumeGroupAdd, and the UUID of the group it makes. */
static int command_vgadd(struct iokit *kit, const char *argument, int count, char **index_texts)
{
	uint8_t input[GROUP_INPUT_CAPACITY] = {0};
	uint8_t output[GROUP_OUTPUT_CAPACITY] = {0};
	size_t output_size = sizeof(output);
	char uuid_text[UUID_TEXT_CAPACITY] = {0};
	char indexes_text[6 * MAX_GROUP_INDEXES] = {0};
	io_object_t connection = 0;
	kern_return_t kr;
	int code;

	if (count > MAX_GROUP_INDEXES)
		return usage("vgadd takes at most 16 volume indexes");
	for (int i = 0; i < count; i++) {
		uint32_t index = 0;

		if (!parse_u32(index_texts[i], &index) || index > UINT8_MAX)
			return usage("every volume index must be a decimal number below 256");
		input[8 + i] = (uint8_t)index;
	}
	input[0] = (uint8_t)count;
	code = open_user_client(kit, argument, &connection);
	if (code != EXIT_OK)
		return code;
	/* The input is the count and the indexes only: 8 bytes, then one byte per index. */
	kr = kit->call_struct_method(connection, SELECTOR_CONTAINER_VOLUME_GROUP_ADD, input,
				     (size_t)(8 + count), output, &output_size);
	kit->service_close(connection);
	format_indexes(indexes_text, sizeof(indexes_text), input + 8, count);
	printf("dtv-apfsvg: VolumeGroupAdd(%s) kr=0x%x\n", indexes_text, (unsigned)kr);
	if (kr != 0)
		return EXIT_REFUSED;
	if (output_size != GROUP_OUTPUT_CAPACITY)
		printf("dtv-apfsvg: the call returned %lu bytes of UUID, not %d\n",
		       (unsigned long)output_size, GROUP_OUTPUT_CAPACITY);
	format_uuid(uuid_text, output);
	printf("uuid=%s\n", uuid_text);
	printf("dtv-apfsvg: %s: volumes %s are in volume group %s\n", bsd_name(argument),
	       indexes_text, uuid_text);
	return EXIT_OK;
}

int main(int argc, char **argv)
{
	struct iokit kit;
	const char *command;
	int code;

	if (argc < 2)
		return usage("no command");
	command = argv[1];
	if (strcmp(command, "getrole") == 0) {
		if (argc != 4)
			return usage("getrole takes a disk and one volume index");
	} else if (strcmp(command, "setrole") == 0) {
		if (argc != 5)
			return usage("setrole takes a disk, one volume index and one role");
	} else if (strcmp(command, "vgadd") == 0) {
		if (argc < 5)
			return usage("vgadd takes a disk and at least two volume indexes");
	} else {
		return usage("unknown command");
	}
	code = iokit_load(&kit);
	if (code != EXIT_OK)
		return code;
	if (strcmp(command, "getrole") == 0)
		return command_getrole(&kit, argv[2], argv[3]);
	if (strcmp(command, "setrole") == 0)
		return command_setrole(&kit, argv[2], argv[3], argv[4]);
	return command_vgadd(&kit, argv[2], argc - 3, argv + 3);
}
