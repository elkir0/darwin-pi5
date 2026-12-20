/*
 * DtvEthArg.h: the one reading of the boot argument dtveth, shared by DtvEthernet and
 * DtvNullEthernet, so that the two cannot disagree on who starts.
 *
 * dtveth=1 and nothing else turns the real controller on: without the argument, with
 * dtveth=0, or with a malformed value, DtvEthernet stays off and the boot is exactly today's
 * (DtvNullEthernet, Q141).  With it, DtvNullEthernet does not start: two IOEthernetControllers
 * would both be en0.
 *
 * A plain function in a header, included by two sources of one kext: static, so that neither
 * source sees the other's copy.
 */

#ifndef DTV_ETH_ARG_H
#define DTV_ETH_ARG_H

#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <string.h>

/* True when the boot argument dtveth says 1: the Raspberry Pi 5's Ethernet is driven. */
static bool dtvEthWanted()
{
	char arg[8] = {};

	/* PE_parse_boot_arg_str copies the argument's text, NUL-terminated, and answers false
	 * when there is no such argument.  "1" alone is on: "1x", "01", "true" are not. */
	if (!PE_parse_boot_arg_str("dtveth", arg, sizeof(arg))) {
		return false;
	}
	return arg[0] == '1' && arg[1] == '\0';
}

/*
 * The address argument dtvether_mac=xx:xx:xx:xx:xx:xx, parsed once for both classes: the
 * address of the null controller, and the real controller's fallback when the firmware has no
 * MAC to give (DtvEthernet.cpp).  Moved here from DtvNullEthernet.cpp; it writes six bytes
 * now, where it wrote an IOEthernetAddress before, and is otherwise unchanged.
 */
static int
dtvHexDigit(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

/* "xx:xx:xx:xx:xx:xx", one or two hex digits per byte; a multicast address (bit 0 of the
 * first byte set) is refused. */
static bool
dtvParseMac(const char *text, uint8_t address[6])
{
	for (unsigned int i = 0; i < 6; i++) {
		unsigned int byte = 0;
		unsigned int digits = 0;
		while (digits < 2) {
			int digit = dtvHexDigit(text[0]);
			if (digit < 0) break;
			byte = byte * 16 + (unsigned int)digit;
			text++;
			digits++;
		}
		if (digits == 0 || (i < 5 && *text != ':') || (i == 5 && *text != '\0')) return false;
		if (i < 5) text++;
		address[i] = (uint8_t)byte;
	}
	return (address[0] & 1) == 0;
}

#endif /* DTV_ETH_ARG_H */
