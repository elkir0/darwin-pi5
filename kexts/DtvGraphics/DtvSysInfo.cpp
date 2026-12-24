/*
 * DtvSysInfo: what System Information and user space read about the machine, published on the
 * LIVE IODeviceTree registry entries after boot (the boot device tree is not changed), the
 * shell of the core dtv_sysinfo.c (see that file for the sources, and kexts/README.md for how a
 * driver is made here).
 *
 * The logic is ported from Project Malum b576465, malum-kext/sysinfo_pi5.cpp (MIT License,
 * Copyright (c) 2026 cam396), which names:
 *   "Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission."
 * Not ported: Malum's kernel plumbing (it hooks Apple's binary through vma2_kpi.hpp; we are a
 * normal kext of our own XNU and use normal IOKit calls), its /product names, and its
 * malum_devfused boot argument.
 *
 * Off by default: without the boot argument dtvsysinfo=1 (any nonzero number; 0 or no argument
 * is off) this start() logs nothing and returns false.  With it, one thread call publishes,
 * once, each property logged as it goes:
 *   - IODeviceTree:/chosen effective-production-status-ap = 1 (4 bytes, little-endian): a
 *     Raspberry Pi 5 is shipping silicon, and user space reads this property to tell
 *     prototypes from production hardware (Malum publish_production_status);
 *   - IODeviceTree:/cpus/cpu0..3 cluster-type = "P" (with its NUL) and /cpus p-core-count = 4
 *     (4 bytes), only when there are exactly 4 CPUs (Malum publish_cpu_cluster); leaving the
 *     boot tree alone preserves XNU's single symmetric scheduling tier;
 *   - IODeviceTree:/chosen dram-vendor-id (4 bytes) and dram-vendor (string) from the
 *     firmware's gencmd "readmr 5" (the JEDEC manufacturer of the LPDDR4X), and
 *     system-firmware-version from gencmd "bootloader_version" (first 2 lines, made one line).
 *
 * Each property is published as OSData, like the DeviceTree properties these live next to
 * (Malum set_data / set_cstr); on this little-endian arm64 a word's memory image is its
 * little-endian bytes.  The firmware calls block (half a second at most each, DtvPlatform.h),
 * so the work runs on a thread call, not in start(): start() runs in the matching thread that
 * also brings the root disk.  On a machine without the Pi's firmware (QEMU) the gencmd calls
 * answer ENODEV and only the two registry-only properties are published.
 *
 * Apple's IOService is the only parent: this class has no Apple parent to declare.  The log
 * strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when __TEXT is empty
 * (ADR 0020).
 */
#include "DtvPlatform.h"
#include "dtv_sysinfo.h"

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSData.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>

class DtvSysInfo : public IOService
{
	OSDeclareDefaultStructors(DtvSysInfo);

	thread_call_t fTick = nullptr;
	struct dtv_sysinfo_state fSys = {};
	bool fDone = false; /* the one publish ran */

	static void tickTrampoline(thread_call_param_t param0, thread_call_param_t param1);
	static int fwProperty(void *ctx, uint32_t tag, void *value, uint32_t bytes);
	static void logCore(void *ctx, const char *fmt, ...);
	void tick();
	void publish();
	void publishCpuCluster(const IORegistryPlane *plane);

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(DtvSysInfo, IOService);

/* --- The ops the core sees ------------------------------------------------------------------ */

int DtvSysInfo::fwProperty(void *ctx, uint32_t tag, void *value, uint32_t bytes)
{
	(void)ctx;
	return dtv_platform_fw_property(tag, value, bytes);
}

/* The core's lines, each already beginning with "dtvsysinfo: ". */
void DtvSysInfo::logCore(void *ctx, const char *fmt, ...)
{
	va_list ap;
	char line[256];

	(void)ctx;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	IOLog("%s", line);
}

/* --- The registry --------------------------------------------------------------------------- */

/* A property as OSData, like the DeviceTree properties it lives next to (M/ set_data). */
static void setData(IORegistryEntry *entry, const char *key, const void *bytes, uint32_t len)
{
	OSData *d = OSData::withBytes(bytes, len);

	if (d != nullptr) {
		entry->setProperty(key, d);
		d->release();
	}
}

/* A NUL-terminated string as OSData, padded with NULs to minLen (M/ set_cstr). */
static void setCstr(IORegistryEntry *entry, const char *key, const char *s, uint32_t minLen)
{
	char buf[128];
	uint32_t n = 0u;
	uint32_t len;

	memset(buf, 0, sizeof(buf));
	while (s[n] && n + 1u < sizeof(buf)) {
		buf[n] = s[n];
		++n;
	}
	len = n + 1u;
	if (len < minLen && minLen <= sizeof(buf)) {
		len = minLen;
	}
	setData(entry, key, buf, len);
}

/*
 * The Cortex-A76 cluster on the live registry entries (M/ publish_cpu_cluster), only when there
 * are exactly 4 CPUs.  Leaving the boot tree alone preserves XNU's single symmetric scheduling
 * tier.
 */
void DtvSysInfo::publishCpuCluster(const IORegistryPlane *plane)
{
	const uint32_t count = 4u;
	IORegistryEntry *cpus;
	IORegistryEntry *cores[4] = {};
	char path[] = "/cpus/cpu0";
	uint32_t found = 0u;
	uint32_t i;

	if (plane == nullptr || ml_get_cpu_count() != count) {
		return;
	}
	cpus = IORegistryEntry::fromPath("/cpus", plane);
	if (cpus == nullptr) {
		return;
	}
	for (; found < count; ++found) {
		path[sizeof(path) - 2u] = (char)('0' + found);
		cores[found] = IORegistryEntry::fromPath(path, plane);
		if (cores[found] == nullptr) {
			break;
		}
	}
	if (found == count) {
		for (i = 0u; i < count; ++i) {
			setData(cores[i], "cluster-type", "P", sizeof("P"));
		}
		setData(cpus, "p-core-count", &count, sizeof(count));
		IOLog("dtvsysinfo: /cpus/cpu0..3 cluster-type \"P\", /cpus p-core-count 4\n");
	}
	for (i = 0u; i < found; ++i) {
		cores[i]->release();
	}
	cpus->release();
}

/* --- The one publish ------------------------------------------------------------------------- */

void DtvSysInfo::publish()
{
	static const struct dtv_sysinfo_ops kOps = {fwProperty, logCore};
	const IORegistryPlane *dtPlane = IORegistryEntry::getPlane("IODeviceTree");
	IORegistryEntry *chosen;
	struct dtv_sysinfo_board board = {};
	uint32_t mr5 = 0u;
	char ver[128];

	dtv_sysinfo_init(&fSys, &kOps, this);
	publishCpuCluster(dtPlane);
	chosen = dtPlane != nullptr ? IORegistryEntry::fromPath("/chosen", dtPlane) : nullptr;
	if (chosen == nullptr) {
		IOLog("dtvsysinfo: IODeviceTree:/chosen not found; nothing published\n");
		return;
	}
	/*
	 * Board revision (tag 0x00010002): installed RAM size (256 MiB << code), PCB maker and
	 * stepping.  "About This Mac" / SPMemoryReporter gets the memory size from hw.memsize
	 * (boot_args.memSizeActual) and the DRAM type/vendor from /chosen; cross-checking against
	 * the board revision here catches a 4 GiB cap on an 8 GB or 16 GB board at first boot.
	 */
	if (dtv_sysinfo_read_board_rev(&fSys, &board)) {
		uint64_t dramSize = 0u;
		OSData *dramData = OSDynamicCast(OSData, chosen->getProperty("dram-size"));

		if (dramData != nullptr && dramData->getLength() >= sizeof(uint64_t)) {
			memcpy(&dramSize, dramData->getBytesNoCopy(), sizeof(uint64_t));
		}
		IOLog("dtvsysinfo: board rev 0x%06x: %s rev 1.%u, %u MiB RAM, board maker %s\n",
		      board.raw, board.model != nullptr ? board.model : "Raspberry Pi",
		      board.pcb_rev, board.mem_mib,
		      board.maker != nullptr ? board.maker : "unknown");
		if (dramSize != 0u && dramSize < ((uint64_t)board.mem_mib << 20) / 2u) {
			IOLog("dtvsysinfo: WARNING: kernel dram-size %llu MiB is less than half "
			      "of board RAM %u MiB (check --upper-bank and payload --mem-size)\n",
			      (unsigned long long)(dramSize >> 20), board.mem_mib);
		}
		/* Every BCM2712 board uses LPDDR4X; SPMemoryReporter displays dram-type next to
		 * hw.memsize and dram-vendor. */
		if (board.processor == 4u && chosen->getProperty("dram-type") == nullptr) {
			setCstr(chosen, "dram-type", "LPDDR4X", 0u);
			IOLog("dtvsysinfo: dram-type \"LPDDR4X\"\n");
		}
	} else {
		IOLog("dtvsysinfo: board revision unavailable\n");
	}
	/* The LPDDR4X's JEDEC manufacturer (M/ publish: read_mr 5, jedec_vendor_name). */
	if (dtv_sysinfo_read_mr(&fSys, 5u, &mr5)) {
		const char *vendor = dtv_sysinfo_jedec_vendor_name(mr5);

		setData(chosen, "dram-vendor-id", &mr5, sizeof(mr5));
		IOLog("dtvsysinfo: dram-vendor-id 0x%02x (%s)\n", mr5,
		      vendor != nullptr ? vendor : "unlisted JEDEC ID");
		if (vendor != nullptr) {
			setCstr(chosen, "dram-vendor", vendor, 16u);
			IOLog("dtvsysinfo: dram-vendor \"%s\"\n", vendor);
		}
	} else {
		IOLog("dtvsysinfo: readmr 5 unavailable: no dram-vendor-id\n");
	}
	/* The bootloader's version, its first 2 lines made one line (M/ publish: gencmd_line). */
	if (dtv_sysinfo_gencmd_line(&fSys, "bootloader_version", 2u, ver, sizeof(ver))) {
		setCstr(chosen, "system-firmware-version", ver, 0u);
		IOLog("dtvsysinfo: system-firmware-version \"%s\"\n", ver);
	} else {
		IOLog("dtvsysinfo: bootloader_version unavailable: no system-firmware-version\n");
	}
	/* Shipping silicon, not a dev-fused prototype (M/ publish_production_status). */
	{
		const uint32_t production = 1u;

		setData(chosen, "effective-production-status-ap", &production, sizeof(production));
	}
	IOLog("dtvsysinfo: effective-production-status-ap 1\n");
	chosen->release();
}

/* --- The thread call ------------------------------------------------------------------------- */

void DtvSysInfo::tickTrampoline(thread_call_param_t param0, thread_call_param_t param1)
{
	(void)param1;
	static_cast<DtvSysInfo *>(param0)->tick();
}

/* The one shot: publish once, then never again. */
void DtvSysInfo::tick()
{
	if (fDone) {
		return;
	}
	fDone = true;
	publish();
}

/* --- start, stop ------------------------------------------------------------------------------ */

bool DtvSysInfo::start(IOService *provider)
{
	int on = 0;

	/* OFF BY DEFAULT: without dtvsysinfo= nothing is logged and start() fails, as a driver
	 * that has no device here would. */
	if (!PE_parse_boot_argn("dtvsysinfo", &on, sizeof(on)) || on == 0) {
		return false;
	}
	if (!IOService::start(provider)) {
		return false;
	}
	fTick = thread_call_allocate(tickTrampoline, this);
	if (fTick == nullptr) {
		IOLog("dtvsysinfo: no thread call: off\n");
		return false;
	}
	/* The firmware calls block (DtvPlatform.h), so the publishing runs on the thread call,
	 * not in this matching thread. */
	thread_call_enter(fTick);
	return true;
}

void DtvSysInfo::stop(IOService *provider)
{
	if (fTick != nullptr) {
		(void)thread_call_cancel_wait(fTick);
	}
	IOService::stop(provider);
}

void DtvSysInfo::free(void)
{
	if (fTick != nullptr) {
		(void)thread_call_free(fTick);
		fTick = nullptr;
	}
	IOService::free();
}
