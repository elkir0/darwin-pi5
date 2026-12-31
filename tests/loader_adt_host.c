/*
 * Host driver for the loader's write of the board's revision into /product
 * (bootloader/src/adt.c, adt_product_revision), built and run by
 * tests/test_loader_adt.py.
 *
 * The walker is compiled unchanged; this program takes the tree the packer
 * builds (tools/adt/adt.py), a model string and its length, and does what the
 * handoff does in step 3 (bootloader/src/boot.c): it calls
 * adt_product_revision on the tree. The model is copied into a buffer of
 * exactly len bytes and the tree is read into a buffer of exactly its size,
 * so a sanitizer build reports any read or write past either.
 *
 *   loader_adt_host <tree.adt> <model> <len>
 *   loader_adt_host <tree.adt> rename <path> <new-name>
 *
 * <len> is decimal: the length of the model string in the firmware's tree,
 * the NUL included -- except in the tests that hand a length that holds no
 * NUL, or none at all. Prints:
 *
 *   adt:     revised 1|0
 *   tree:
 *   the tree, as it was left
 *
 * rename does what the loader does for the panic log (bootloader/src/paniclog.c,
 * paniclog_enable): it calls adt_put_name on the node at <path>. Prints:
 *
 *   adt:     renamed 1|0
 *   tree:
 *   the tree, as it was left
 */

#include "adt.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *load(const char *path, long *size)
{
	FILE *file = fopen(path, "rb");
	uint8_t *blob;

	if (file == 0 || fseek(file, 0, SEEK_END) != 0 || (*size = ftell(file)) <= 0 ||
	    fseek(file, 0, SEEK_SET) != 0) {
		return 0;
	}
	blob = malloc((size_t)*size);
	if (blob != 0 && fread(blob, 1, (size_t)*size, file) != (size_t)*size) {
		free(blob);
		blob = 0;
	}
	fclose(file);
	return blob;
}

int main(int argc, char **argv)
{
	uint8_t *adt;
	char *model = 0;
	long size;
	long len;
	long available;
	int revised;

	if (argc != 4 && !(argc == 5 && strcmp(argv[2], "rename") == 0)) {
		fprintf(stderr, "usage: %s <tree.adt> <model> <len>\n"
			       "       %s <tree.adt> rename <path> <new-name>\n",
			argv[0], argv[0]);
		return 2;
	}
	adt = load(argv[1], &size);
	if (adt == 0) {
		fprintf(stderr, "%s: cannot read %s\n", argv[0], argv[1]);
		return 2;
	}
	if (argc == 5) {
		/* The new name in a buffer of exactly its length, the NUL included:
		 * a read past it is caught. */
		available = (long)strlen(argv[4]) + 1;
		model = malloc((size_t)available);
		if (model == 0) {
			return 2;
		}
		memcpy(model, argv[4], (size_t)available);
		revised = adt_put_name(adt, argv[3], model);
		printf("adt:     renamed %d\n", revised);
		printf("tree:\n");
		fwrite(adt, 1, (size_t)size, stdout);
		free(model);
		free(adt);
		return ferror(stdout) ? 1 : 0;
	}
	len = strtol(argv[3], 0, 10);
	if (len < 0 || len > 0x7fffffff) {
		fprintf(stderr, "%s: bad length %s\n", argv[0], argv[3]);
		return 2;
	}
	/* The model in a buffer of exactly len bytes: a read past it is caught. */
	model = calloc(len > 0 ? (size_t)len : 1u, 1u);
	if (model == 0) {
		return 2;
	}
	available = (long)strlen(argv[2]) + 1; /* the argument's own NUL included */
	memcpy(model, argv[2], (size_t)(available < len ? available : len));
	revised = adt_product_revision(adt, model, (int)len);
	printf("adt:     revised %d\n", revised);
	printf("tree:\n");
	fwrite(adt, 1, (size_t)size, stdout);
	free(model);
	free(adt);
	return ferror(stdout) ? 1 : 0;
}
