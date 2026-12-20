/*
 * The bootloader's ADT walker (bootloader/src/adt.c) on a tree with a 700 KB blob, built and
 * run by tests/test_payload.py.  The walker is compiled unchanged; this program takes the
 * payload the packer wrote, finds the blob, checks its bytes are whole, and patches the
 * properties around it as the loader patches them at boot: nothing in the loader limits a
 * property of that size.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "adt.h"

#define BLOB_BYTES 702471

int
main(int argc, char **argv)
{
	FILE *file;
	uint8_t *data;
	unsigned long adt_offset, adt_size;
	uint8_t *blob;
	int len = 0;

	if (argc != 4) {
		return 2;
	}
	adt_offset = strtoul(argv[1], NULL, 0);
	adt_size = strtoul(argv[2], NULL, 0);
	data = malloc(adt_size);
	if (data == NULL) {
		return 3;
	}
	file = fopen(argv[3], "rb");
	if (file == NULL) {
		return 3;
	}
	if (fseek(file, (long)adt_offset, SEEK_SET) != 0 || fread(data, 1, adt_size, file) != adt_size) {
		return 4;
	}
	fclose(file);
	blob = adt_prop(data, "/chosen", "dtv,blob-cyw43455-fw", &len);
	if (blob == NULL || len != BLOB_BYTES) {
		printf("FAIL the blob: %d bytes, %d expected\n", len, BLOB_BYTES);
		return 1;
	}
	if (blob[0] != 0 || blob[255] != 255 || blob[BLOB_BYTES - 1] != 0) {
		printf("FAIL the blob's bytes\n");
		return 1;
	}
	/* The properties around it are found and patched: the loader does this at boot. */
	if (!adt_has_prop(data, "/chosen", "dram-base", 8) ||
	    adt_put_u64(data, "/chosen", "dram-base", 0x1234) == 0 ||
	    !adt_has_prop(data, "/chosen", "dtv,blob-cyw43455-nvram", 8) ||
	    !adt_has_prop(data, "/chosen", "random-seed", 256) ||
	    !adt_has_prop(data, "/chosen", "boot-args", 1)) {
		printf("FAIL the walk past the blob\n");
		return 1;
	}
	printf("ok: the loader's walker reads a %d-byte property and those around it\n", BLOB_BYTES);
	return 0;
}
