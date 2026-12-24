/*
 * dtv-btprobe: the probe of the darwin-pi5 Bluetooth driver (kexts/DtvGraphics/DtvBluetooth.cpp,
 * core dtv_bt.c), for the bench.  IOKit and the serial port only; nothing here changes the
 * board's state beyond what an HCI_Reset does, which bluetoothd sends first of all anyway:
 *
 *   1. finds the driver's port: the service named BLTH that IOSerialBSDClient made /dev/cu.BLTH
 *      of, and prints what the driver published of its bring-up (the FIFO's depth, whether the
 *      UART runs on its interrupt, the firmware's versions) and what the device tree's node
 *      named bluetooth says (the transport bluetoothd reads there, the baud BlueTool reads);
 *   2. opens /dev/cu.BLTH raw (the link stays at 3 Mbaud whatever the termios asks: the driver
 *      records the rate and keeps the chip's), sends HCI_Reset then HCI_Read_Local_Version, and
 *      prints the answers as the Bluetooth specification lays them out (Core Vol 4 Part E §5.4);
 *   3. everything is bounded to ten seconds: a chip that does not answer is said, not waited for.
 *
 * Nothing of a device is printed: no address, no name.  Root is not needed to read the registry;
 * the port is opened as whoever may open /dev/cu.BLTH.  If bluetoothd holds the port the open
 * fails with "Resource busy": the probe says so and stops.
 *
 * Built by scripts/build-bt-tool.sh.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define PROBE_SECONDS 10
#define H4_COMMAND 0x01
#define H4_EVENT 0x04
#define HCI_RESET 0x0c03
#define HCI_READ_LOCAL_VERSION 0x1001
#define HCI_EVENT_COMMAND_COMPLETE 0x0e

/* The driver's answer to HCI_Reset, then to HCI_Read_Local_Version, as bytes on the wire. */
static const uint8_t kReset[] = {H4_COMMAND, 0x03, 0x0c, 0x00};
static const uint8_t kReadLocalVersion[] = {H4_COMMAND, 0x01, 0x10, 0x00};

static io_registry_entry_t gPort = IO_OBJECT_NULL;

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void print_number(io_registry_entry_t entry, const char *name, const char *what)
{
	CFStringRef key =
	    CFStringCreateWithCString(kCFAllocatorDefault, name, kCFStringEncodingUTF8);
	CFTypeRef value;

	if (key == NULL) {
		return;
	}
	value = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
	CFRelease(key);
	if (value == NULL) {
		return;
	}
	if (CFNumberGetTypeID() == CFGetTypeID(value)) {
		long long n = 0;

		CFNumberGetValue((CFNumberRef)value, kCFNumberLongLongType, &n);
		printf("  %-22s %lld  (%s)\n", name, n, what);
	} else if (CFBooleanGetTypeID() == CFGetTypeID(value)) {
		printf("  %-22s %s  (%s)\n", name,
		       CFBooleanGetValue((CFBooleanRef)value) ? "yes" : "no", what);
	} else if (CFStringGetTypeID() == CFGetTypeID(value)) {
		char text[128];

		if (CFStringGetCString((CFStringRef)value, text, sizeof(text),
				       kCFStringEncodingUTF8)) {
			printf("  %-22s %s  (%s)\n", name, text, what);
		}
	}
	CFRelease(value);
}

/* What the driver and the device tree say, before the port is touched. */
static bool find_port(char *path, size_t cap)
{
	io_iterator_t iterator = IO_OBJECT_NULL;
	io_registry_entry_t nub = IO_OBJECT_NULL;
	CFTypeRef value;
	const char *base = NULL;
	char name[64] = "";

	/* The stream the driver registered: named BLTH, as the UART Macs' controllers are. */
	if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceNameMatching("BLTH"),
					 &iterator) != KERN_SUCCESS) {
		return false;
	}
	gPort = IOIteratorNext(iterator);
	IOObjectRelease(iterator);
	if (gPort == IO_OBJECT_NULL) {
		return false;
	}
	printf("port BLTH in the registry:\n");
	print_number(gPort, "DtvBtFifo", "the UART's FIFO, bytes, measured in its loopback");
	print_number(gPort, "DtvBtInterruptDriven",
		     "the UART runs on its interrupt, or the thread polls");
	print_number(gPort, "DtvBtHciVersion", "the firmware's HCI version");
	print_number(gPort, "DtvBtHciRevision", "its HCI revision");
	print_number(gPort, "DtvBtLmpSubversion", "its LMP subversion");
	print_number(gPort, "DtvBtManufacturer", "its manufacturer");
	print_number(gPort, "DtvBtFirmwareBytes", "the .hcd it loaded, bytes");
	print_number(gPort, "DtvBtFirmwareRecords", "the .hcd it loaded, records");
	print_number(gPort, "DtvBtScoRoute", "a headset's voice goes over HCI");
	print_number(gPort, "DtvBtAddressSource", "where the chip's address came from");

	/* The device IOSerialBSDClient made of IOTTYBaseName: /dev/cu.<name>. */
	value =
	    IORegistryEntryCreateCFProperty(gPort, CFSTR("IOTTYBaseName"), kCFAllocatorDefault, 0);
	if (value == NULL || CFGetTypeID(value) != CFStringGetTypeID()) {
		fprintf(stderr,
			"dtv-btprobe: the port has no IOTTYBaseName: IOSerialBSDClient is not "
			"in this image\n");
		if (value != NULL) {
			CFRelease(value);
		}
		return false;
	}
	if (!CFStringGetCString((CFStringRef)value, name, sizeof(name), kCFStringEncodingUTF8)) {
		CFRelease(value);
		return false;
	}
	CFRelease(value);
	base = name;
	if (snprintf(path, cap, "/dev/cu.%s", base) >= (int)cap) {
		return false;
	}
	printf("  its device: %s\n", path);

	/* The device tree's node named bluetooth, which bluetoothd and BlueTool read. */
	nub = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("bluetooth"));
	if (nub == IO_OBJECT_NULL) {
		printf("  no device-tree node named bluetooth (tools.payload pack --bluetooth): "
		       "bluetoothd will pick its transport from the port BLTH alone\n");
	} else {
		CFTypeRef encoding = IORegistryEntryCreateCFProperty(
		    nub, CFSTR("transport-encoding"), kCFAllocatorDefault, 0);
		CFTypeRef speed = IORegistryEntryCreateCFProperty(nub, CFSTR("transport-speed"),
								  kCFAllocatorDefault, 0);

		if (encoding != NULL && CFGetTypeID(encoding) == CFDataGetTypeID() &&
		    CFDataGetLength((CFDataRef)encoding) == 4) {
			uint32_t n = 0;

			memcpy(&n, CFDataGetBytePtr((CFDataRef)encoding), 4);
			printf("  device tree bluetooth: transport-encoding %u (%s)\n", n,
			       n == 3u ? "UART" : "not UART: bluetoothd will not use this port");
		} else {
			printf("  device tree bluetooth: no transport-encoding (four bytes)\n");
		}
		if (speed != NULL && CFGetTypeID(speed) == CFDataGetTypeID() &&
		    CFDataGetLength((CFDataRef)speed) == 4) {
			uint32_t n = 0;

			memcpy(&n, CFDataGetBytePtr((CFDataRef)speed), 4);
			printf("  device tree bluetooth: transport-speed %u baud\n", n);
		}
		if (encoding != NULL) {
			CFRelease(encoding);
		}
		if (speed != NULL) {
			CFRelease(speed);
		}
		IOObjectRelease(nub);
	}
	return true;
}

/* Writes all of `n` bytes, bounded. */
static bool write_all(int fd, const uint8_t *bytes, size_t n)
{
	ssize_t done = write(fd, bytes, n);

	if (done < 0 || (size_t)done != n) {
		fprintf(stderr,
			"dtv-btprobe: write of %zu bytes answered %zd (%s): the chip keeps CTS "
			"low, or the port is gone\n",
			n, done, strerror(errno));
		return false;
	}
	return true;
}

/* One line of an event's parameters, without an address: what Read_Local_Version returns. */
static void print_version(const uint8_t *p, uint32_t len)
{
	if (len < 9u) {
		printf("  Read_Local_Version: %u bytes of parameters, 9 expected\n", len);
		return;
	}
	printf(
	    "  Read_Local_Version: status %u, HCI version %u, HCI revision 0x%04x, LMP version %u, "
	    "manufacturer 0x%04x, LMP subversion 0x%04x\n",
	    p[0], p[1], (unsigned)p[2] | ((unsigned)p[3] << 8), p[4],
	    (unsigned)p[5] | ((unsigned)p[6] << 8), (unsigned)p[7] | ((unsigned)p[8] << 8));
}

/*
 * Reads the stream for `seconds` at most and follows the H4 framing of it (Core Vol 4 Part A):
 * a packet that is not an event is skipped by its length, each event is taken whole, and each
 * Command Complete is printed as it comes.  Answers whether the one of `wanted` came.
 */
static bool read_answer(int fd, uint16_t wanted, double seconds)
{
	double deadline = now_s() + seconds;
	uint8_t event[3 + 255];
	uint32_t used = 0; /* the bytes of the event being taken */
	uint32_t skip = 0; /* the bytes still to skip of a packet that is not an event */
	uint8_t type = 0, at = 0, low = 0;
	bool done = false;

	while (now_s() < deadline && !done) {
		struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
		ssize_t got;
		uint8_t byte;

		if (poll(&pfd, 1, 200) <= 0) {
			continue;
		}
		got = read(fd, &byte, 1);
		if (got != 1) {
			if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
				continue;
			}
			printf("  read answered %zd (%s)\n", got,
			       got < 0 ? strerror(errno)
				       : "the end of "
					 "the port");
			return false;
		}
		if (used != 0u) { /* inside an event */
			event[used++] = byte;
			if (used < 3u || used < 3u + event[2]) {
				continue;
			}
			if (event[1] == HCI_EVENT_COMMAND_COMPLETE && event[2] >= 4u) {
				uint16_t opcode = (uint16_t)event[4] | ((uint16_t)event[5] << 8);

				done = done || opcode == wanted;
				if (opcode == HCI_RESET) {
					printf("  HCI_Reset: status %u\n", event[6]);
				} else if (opcode == HCI_READ_LOCAL_VERSION) {
					print_version(event + 6, event[2] - 2u);
				} else {
					printf("  Command Complete of opcode 0x%04x, status %u\n",
					       opcode, event[6]);
				}
			} else {
				printf("  event 0x%02x of %u bytes, passed over\n", event[1],
				       event[2]);
			}
			used = 0u;
		} else if (skip != 0u) {
			skip--;
		} else if (type == 0u) {
			if (byte == H4_EVENT) {
				event[0] = byte;
				used = 1u;
			} else if (byte == 0x02u || byte == 0x03u || byte == 0x05u) {
				type = byte; /* ACL, SCO or ISO: a header, then a length */
				at = 0u;
			} else {
				printf("  a byte 0x%02x that starts no packet: the stream is out "
				       "of step\n",
				       byte);
			}
		} else {
			at++;
			if (byte == 0x02u || type == 0x05u ? at < 4u : at < 3u) {
				low = byte;
			} else {
				skip =
				    (byte == 0x02u || type == 0x05u)
					? (uint32_t)low |
					      ((uint32_t)(type == 0x05u ? byte & 0x3fu : byte) << 8)
					: byte;
				type = 0u;
			}
		}
	}
	if (!done) {
		printf("  no answer to %s in %.0f s\n",
		       wanted == HCI_RESET ? "HCI_Reset" : "Read_Local_Version", seconds);
	}
	return done;
}

int main(void)
{
	char path[64];
	struct termios tio;
	int fd;
	bool ok;

	if (!find_port(path, sizeof(path))) {
		printf("no Bluetooth port: the driver is off (no dtvbt=1), or its chip did not "
		       "answer, or no firmware was in the payload\n");
		return 1;
	}
	fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (fd < 0) {
		printf("%s could not be opened (%s)%s\n", path, strerror(errno),
		       errno == EBUSY ? ": another program holds it, bluetoothd most likely" : "");
		if (gPort != IO_OBJECT_NULL) {
			IOObjectRelease(gPort);
		}
		return 1;
	}
	if (tcgetattr(fd, &tio) != 0) {
		printf("the port's termios could not be read (%s)\n", strerror(errno));
		close(fd);
		return 1;
	}
	cfmakeraw(&tio);
	tio.c_cflag = (tio.c_cflag & ~CSIZE) | CS8; /* eight bits */
	tio.c_cflag &= ~(PARENB | CSTOPB);	    /* no parity, one stop bit */
	tio.c_cflag |= CLOCAL | CREAD;
	tio.c_cc[VMIN] = 0;
	tio.c_cc[VTIME] = 0;
	/* The rate asked is 115200, the chip's ROM's: the driver records it and keeps the link
	 * at 3 Mbaud, so the number does not matter, only that it is a known one. */
	if (cfsetspeed(&tio, B115200) != 0 || tcsetattr(fd, TCSANOW, &tio) != 0) {
		printf("the port's termios could not be set (%s)\n", strerror(errno));
		close(fd);
		return 1;
	}
	printf("probing %s, bounded to %u s:\n", path, PROBE_SECONDS);
	ok = write_all(fd, kReset, sizeof(kReset));
	if (ok) {
		ok = read_answer(fd, HCI_RESET, PROBE_SECONDS / 2u);
	}
	if (ok) {
		ok = write_all(fd, kReadLocalVersion, sizeof(kReadLocalVersion));
	}
	if (ok) {
		ok = read_answer(fd, HCI_READ_LOCAL_VERSION, PROBE_SECONDS / 2u);
	}
	close(fd);
	if (gPort != IO_OBJECT_NULL) {
		IOObjectRelease(gPort);
	}
	printf("%s\n",
	       ok ? "the chip answers on this port" : "the chip does not answer on this port");
	return ok ? 0 : 1;
}
