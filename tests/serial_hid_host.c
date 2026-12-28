/*
 * serial_hid_host.c: the kernel's dtv_serial_hid.h (the bench's keyboard and pointer over the
 * serial line) over standard input, for tests/test_serial_hid.py.
 *
 * Each line of the input is a time in milliseconds and characters in hexadecimal.  What the kernel
 * would do is said: "console XX" for a character left to the console, "keyboard" or "pointer" and
 * the bytes of a report, "let go ..." for one it makes itself.  The time runs in steps of 100 ms
 * between two lines, as the driver's thread wakes while something is held.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_serial_hid.h"

static const char *const names[] = {"keyboard", "pointer"};
static struct dtv_serial_hid_held held[DTV_SERIAL_HID_KINDS];

static void say(const char *before, const struct dtv_serial_hid_report *r)
{
	printf("%s%s ", before, names[r->kind]);
	for (unsigned i = 0; i < r->len; i++) {
		printf("%02x", r->data[i]);
	}
	printf("\n");
}

static void wake(unsigned long long now_us)
{
	for (unsigned kind = 0; kind < DTV_SERIAL_HID_KINDS; kind++) {
		struct dtv_serial_hid_report r;

		if (dtv_serial_hid_let_go(&held[kind], now_us, &r)) {
			printf("%llu ms: ", now_us / 1000u);
			say("let go ", &r);
		}
	}
}

static void descriptor(const char *name, const uint8_t *bytes, size_t size)
{
	printf("%s ", name);
	for (size_t i = 0; i < size; i++) {
		printf("%02x", bytes[i]);
	}
	printf("\n");
}

int main(int argc, char **argv)
{
	static struct dtv_serial_hid_parser parser;
	static char line[1 << 20];
	unsigned long long now = 0;

	if (argc > 1 && strcmp(argv[1], "descriptors") == 0) {
		descriptor("keyboard", dtv_serial_hid_keyboard_desc,
			   sizeof(dtv_serial_hid_keyboard_desc));
		descriptor("pointer", dtv_serial_hid_pointer_desc,
			   sizeof(dtv_serial_hid_pointer_desc));
		return 0;
	}
	while (fgets(line, sizeof(line), stdin) != NULL) {
		char *at;
		unsigned long long then = strtoull(line, &at, 10) * 1000u;

		for (; now + 100000u < then; now += 100000u) {
			wake(now + 100000u);
		}
		now = then;
		wake(now);
		at += strspn(at, " ");
		for (unsigned c; sscanf(at, "%2x", &c) == 1; at += 2) {
			switch (dtv_serial_hid_take(&parser, (uint8_t)c)) {
			case DTV_SERIAL_HID_NOT_OURS:
				printf("console %02x\n", c);
				break;
			case DTV_SERIAL_HID_TAKEN:
				break;
			case DTV_SERIAL_HID_REPORT:
				dtv_serial_hid_note(&held[parser.report.kind], &parser.report, now);
				say("", &parser.report);
				break;
			}
		}
	}
	printf("%u good, %u bad\n", parser.good, parser.bad);
	return 0;
}
