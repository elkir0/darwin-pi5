/*
 * DtvEdid: the monitor's EDID, read from the firmware and logged, the shell of the core
 * dtv_edid.c (see that file for the sources, and kexts/README.md for how a driver is made
 * here).
 *
 * Off by default: without the boot argument dtvedid=1 (any nonzero number; 0 or no argument
 * is off) this start() logs nothing and returns false.  With it, one thread call reads the
 * EDID blocks through the firmware (GET_EDID_BLOCK), reads the firmware's view of the display
 * (GET_NUM_DISPLAYS, GET_DISPLAY_SETTINGS), parses the EDID and logs it, every line beginning
 * "DtvEdid: ": the monitor's identity and the checksum results, the firmware's display count
 * and settings, one line per mode, each DTD's timings, the audio descriptors and the HDMI
 * sink flag, and the raw bytes as hex, 32 a line.  It publishes DtvEDID (OSData, the raw
 * bytes), DtvEDIDPreferred (a string "WxH@R.RRR") and DtvEDIDAudio (OSBoolean, true when the
 * sink takes 2-channel LPCM at 48 kHz -- dtv_edid_takes_lpcm48(); published only when the
 * EDID parsed, so an unread EDID means no property) on the service.  start() calls
 * registerService(): without it the service is invisible to user-space matching (IOKitLib.h:
 * matching sees registered services only), and the audio plug-ins read DtvEDIDAudio through
 * IOServiceGetMatchingService (tools/audio/common/dtv_audio_choice_iokit.c).  Nothing else:
 * no mode is set, nothing is written to the firmware, and DtvMobileFramebuffer is not touched.
 *
 * The firmware calls block (half a second at most each, DtvPlatform.h), so the work runs on a
 * thread call, not in start(): start() runs in the matching thread that also brings the root
 * disk.
 *
 * Apple's IOService is the only parent: this class has no Apple parent to declare.  The log
 * strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when __TEXT is
 * empty (ADR 0020).
 */
#include "DtvEdidOps.h"
#include "DtvPlatform.h"
#include "dtv_edid.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>

class DtvEdid : public IOService
{
	OSDeclareDefaultStructors(DtvEdid);

	thread_call_t fTick = nullptr;
	bool fDone = false; /* the one read ran */
	uint8_t fRaw[DTV_EDID_MAX_BLOCKS * DTV_EDID_BLOCK_BYTES];
	size_t fRawLen = 0u;
	struct dtv_edid_info fEdid;

	static void tickTrampoline(thread_call_param_t param0, thread_call_param_t param1);
	void tick();
	void logParsed();
	void publish(bool parsed);

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(DtvEdid, IOService);

/* --- The ops the core sees ------------------------------------------------------------------ */

/*
 * GET_EDID_BLOCK takes a 4-byte request (the block number) and answers 136 bytes: announced whole,
 * the request is refused (firmware status 0x80000001, m27-hw-91). When it is refused even so, the
 * per-display tag GET_EDID_BLOCK_DISPLAY (0x00030023: block, display id, 128 bytes; HDMI0 and HDMI1
 * are displays 2 and 7) is asked, as Project Malum's vc_mailbox.cpp does, and its answer given in
 * the first tag's layout.
 */
static int dtvEdidFwProperty(void *ctx, uint32_t tag, void *value, uint32_t bytes)
{
	(void)ctx;
	if (tag != DTV_EDID_TAG_GET_EDID_BLOCK || bytes < 136u) {
		return dtv_platform_fw_property(tag, value, bytes);
	}
	uint32_t *w = (uint32_t *)value;
	const uint32_t block = w[0];
	int rc = dtv_platform_fw_property_req(tag, value, bytes, 4u);

	if (rc == 0 && w[1] == 0u) {
		return 0;
	}
	/* the display that gave block 0 gives the others: the one without a monitor answers zeros
	 * (m27-hw-92) */
	static uint32_t found;
	static const uint32_t displays[] = {2u, 7u};
	for (unsigned i = 0; i < sizeof(displays) / sizeof(displays[0]); i++) {
		uint32_t r[34] = {block, displays[i]};

		if (block != 0u && found != 0u && displays[i] != found) {
			continue;
		}
		/* block 0 must start with the EDID header 00 ff ff ff ff ff ff 00 */
		if (dtv_platform_fw_property_req(0x00030023u, r, sizeof(r), 8u) == 0 &&
		    (block != 0u || (r[2] == 0xffffff00u && r[3] == 0x00ffffffu))) {
			if (block == 0u) {
				found = displays[i];
			}
			IOLog("DtvEdid: block %u read with GET_EDID_BLOCK_DISPLAY, display %u\n",
			      block, displays[i]);
			w[0] = block;
			w[1] = 0u;
			memcpy(&w[2], &r[2], 128u);
			return 0;
		}
	}
	return rc != 0 ? rc : 5;
}

/* The core's lines, each already beginning with "DtvEdid: ". */
static void dtvEdidLogCore(void *ctx, const char *fmt, ...)
{
	va_list ap;
	char line[256];

	(void)ctx;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	IOLog("%s", line);
}

const struct dtv_edid_ops *dtvEdidOps(void)
{
	static const struct dtv_edid_ops kOps = {dtvEdidFwProperty, dtvEdidLogCore};

	return &kOps;
}

/* --- The log's helpers ---------------------------------------------------------------------- */

static const char *dtvEdidSrcName(uint8_t src)
{
	switch (src) {
	case DTV_EDID_SRC_DTD:
		return "dtd";
	case DTV_EDID_SRC_ESTABLISHED:
		return "est";
	case DTV_EDID_SRC_STANDARD:
		return "std";
	case DTV_EDID_SRC_VIC:
		return "vic";
	}
	return "?";
}

/* The sample rates of a short audio descriptor's mask, as "32,44.1,48,..." (CTA-861). */
static void dtvEdidRateNames(uint8_t mask, char *out, size_t cap)
{
	static const struct {
		uint8_t bit;
		const char *name;
	} kRates[] = {
	    {DTV_EDID_SR_32, "32"},	{DTV_EDID_SR_44_1, "44.1"}, {DTV_EDID_SR_48, "48"},
	    {DTV_EDID_SR_88_2, "88.2"}, {DTV_EDID_SR_96, "96"},	    {DTV_EDID_SR_176_4, "176.4"},
	    {DTV_EDID_SR_192, "192"},
	};
	size_t n = 0u;
	size_t i;

	out[0] = '\0';
	for (i = 0u; i < sizeof(kRates) / sizeof(kRates[0]); ++i) {
		if ((mask & kRates[i].bit) == 0u) {
			continue;
		}
		n += (size_t)snprintf(out + n, cap - n, "%s%s", n == 0u ? "" : ",", kRates[i].name);
	}
}

/* --- The one read ---------------------------------------------------------------------------- */

void DtvEdid::tick()
{
	const struct dtv_edid_ops *ops = dtvEdidOps();
	uint32_t count = 0u;
	uint32_t i;
	int rc;

	if (fDone) {
		return;
	}
	fDone = true;

	rc = dtv_edid_read(ops, this, fRaw, sizeof(fRaw), &fRawLen);
	if (rc != 0 && fRawLen == 0u) {
		IOLog("DtvEdid: no EDID: the read failed (rc %d)\n", rc);
		return;
	}
	if (rc != 0) {
		IOLog("DtvEdid: the read stopped early (rc %d), %u bytes kept\n", rc,
		      (unsigned int)fRawLen);
	}

	/* The firmware's view of the display, as it reports it. */
	if (dtv_edid_display_count(ops, this, &count) == DTV_EDID_OK) {
		IOLog("DtvEdid: firmware displays %u\n", count);
		for (i = 0u; i < count && i < 4u; ++i) {
			struct dtv_edid_display d;

			if (dtv_edid_display_settings(ops, this, i, &d) == DTV_EDID_OK) {
				IOLog("DtvEdid: firmware display %u: %ux%u depth %u pitch %u\n", i,
				      d.width, d.height, d.depth, d.pitch);
			} else {
				IOLog("DtvEdid: firmware display %u: settings unavailable\n", i);
			}
		}
	} else {
		IOLog("DtvEdid: firmware display count unavailable\n");
	}

	if (!dtv_edid_parse(fRaw, fRawLen, &fEdid)) {
		/* fRawLen is at least one block here, so checksum_ok[0] exists. */
		IOLog("DtvEdid: EDID refused: header %s, block 0 checksum %s\n",
		      fEdid.header_ok ? "ok" : "BAD", fEdid.checksum_ok[0] ? "ok" : "BAD");
		publish(false);
		return;
	}
	logParsed();
	publish(true);
}

void DtvEdid::logParsed()
{
	uint32_t i;

	IOLog("DtvEdid: manufacturer %s product 0x%04x version %u.%u extensions %u blocks %u\n",
	      fEdid.manufacturer, fEdid.product_code, fEdid.version, fEdid.revision,
	      fEdid.extension_count, fEdid.blocks);
	IOLog("DtvEdid: header %s\n", fEdid.header_ok ? "ok" : "BAD");
	for (i = 0u; i < fEdid.blocks; ++i) {
		IOLog("DtvEdid: block %u checksum %s\n", i, fEdid.checksum_ok[i] ? "ok" : "BAD");
	}
	if (fEdid.name_present) {
		IOLog("DtvEdid: name \"%s\"\n", fEdid.name);
	}
	for (i = 0u; i < fEdid.mode_count; ++i) {
		const struct dtv_edid_mode *m = &fEdid.modes[i];

		IOLog("DtvEdid: mode %ux%u@%u.%03u Hz src=%s%s%s\n", m->width, m->height,
		      m->refresh_mhz / 1000u, m->refresh_mhz % 1000u, dtvEdidSrcName(m->src),
		      m->preferred ? " preferred" : "", m->native ? " native" : "");
	}
	for (i = 0u; i < fEdid.dtd_count; ++i) {
		const struct dtv_edid_dtd *d = &fEdid.dtds[i];
		uint16_t h_back = (d->h_front + d->h_sync <= d->h_blank)
				      ? (uint16_t)(d->h_blank - d->h_front - d->h_sync)
				      : 0u;
		uint16_t v_back = (d->v_front + d->v_sync <= d->v_blank)
				      ? (uint16_t)(d->v_blank - d->v_front - d->v_sync)
				      : 0u;

		IOLog("DtvEdid: dtd %u: %ux%u@%u.%03u Hz pclk %u kHz h blank %u (front %u sync %u "
		      "back %u) v blank %u (front %u sync %u back %u) sync %cH %cV%s%s\n",
		      i, d->h_active, d->v_active, d->refresh_mhz / 1000u, d->refresh_mhz % 1000u,
		      d->pclk_khz, d->h_blank, d->h_front, d->h_sync, h_back, d->v_blank,
		      d->v_front, d->v_sync, v_back, d->h_sync_positive ? '+' : '-',
		      d->v_sync_positive ? '+' : '-', d->interlaced ? " interlaced" : "",
		      d->preferred ? " preferred" : "");
	}
	IOLog("DtvEdid: hdmi sink %s basic audio %s\n", fEdid.hdmi_sink ? "yes" : "no",
	      fEdid.basic_audio ? "yes" : "no");
	for (i = 0u; i < fEdid.audio_count; ++i) {
		const struct dtv_edid_audio *a = &fEdid.audio[i];
		char rates[64];
		char depths[32];

		dtvEdidRateNames(a->sample_rates, rates, sizeof(rates));
		if (a->format_code == 1u) {
			/* LPCM: the third byte is the bit depth mask (CTA-861). */
			snprintf(depths, sizeof(depths), "%s%s%s",
				 (a->bit_depths & DTV_EDID_DEPTH_16) ? "16" : "",
				 (a->bit_depths & DTV_EDID_DEPTH_20) ? ",20" : "",
				 (a->bit_depths & DTV_EDID_DEPTH_24) ? ",24" : "");
			IOLog("DtvEdid: audio %u: format %u max channels %u rates %s depths %s\n",
			      i, a->format_code, a->max_channels, rates, depths);
		} else {
			IOLog("DtvEdid: audio %u: format %u max channels %u rates %s\n", i,
			      a->format_code, a->max_channels, rates);
		}
	}
	/* The raw EDID, 32 bytes a line. */
	for (i = 0u; i < fRawLen; i += 32u) {
		char line[128];
		size_t n =
		    (size_t)snprintf(line, sizeof(line), "DtvEdid: raw %03u:", (unsigned int)i);
		uint32_t j;

		for (j = i; j < i + 32u && j < fRawLen && n + 4u < sizeof(line); ++j) {
			n += (size_t)snprintf(line + n, sizeof(line) - n, " %02x", fRaw[j]);
		}
		IOLog("%s\n", line);
	}
}

/* --- The properties --------------------------------------------------------------------------- */

void DtvEdid::publish(bool parsed)
{
	uint32_t i;

	if (fRawLen > 0u) {
		OSData *d = OSData::withBytes(fRaw, (uint32_t)fRawLen);

		if (d != nullptr) {
			setProperty("DtvEDID", d);
			d->release();
		}
	}
	if (parsed) {
		/* The sound the sink takes, for the audio plug-ins.  Only when the EDID parsed:
		 * an unread EDID publishes no property, and the plug-ins then trust the boot
		 * argument (tools/audio/common/dtv_audio_choice.c). */
		setProperty("DtvEDIDAudio",
			    dtv_edid_takes_lpcm48(&fEdid) ? kOSBooleanTrue : kOSBooleanFalse);
	}
	for (i = 0u; i < fEdid.mode_count; ++i) {
		const struct dtv_edid_mode *m = &fEdid.modes[i];

		if (!m->preferred) {
			continue;
		}
		char s[32];
		OSString *os;

		snprintf(s, sizeof(s), "%ux%u@%u.%03u", m->width, m->height, m->refresh_mhz / 1000u,
			 m->refresh_mhz % 1000u);
		os = OSString::withCString(s);
		if (os != nullptr) {
			setProperty("DtvEDIDPreferred", os);
			os->release();
		}
		IOLog("DtvEdid: preferred %s\n", s);
		break;
	}
}

/* --- The thread call -------------------------------------------------------------------------- */

void DtvEdid::tickTrampoline(thread_call_param_t param0, thread_call_param_t param1)
{
	(void)param1;
	static_cast<DtvEdid *>(param0)->tick();
}

/* --- start, stop ------------------------------------------------------------------------------ */

bool DtvEdid::start(IOService *provider)
{
	int on = 0;

	/* OFF BY DEFAULT: without dtvedid= nothing is logged and start() fails, as a driver
	 * that has no device here would. */
	if (!PE_parse_boot_argn("dtvedid", &on, sizeof(on)) || on == 0) {
		return false;
	}
	if (!IOService::start(provider)) {
		return false;
	}
	fTick = thread_call_allocate(tickTrampoline, this);
	if (fTick == nullptr) {
		IOLog("DtvEdid: no thread call: off\n");
		return false;
	}
	/* The firmware calls block (DtvPlatform.h), so the read runs on the thread call, not in
	 * this matching thread. */
	thread_call_enter(fTick);
	/* Register so user-space matching sees the service (IOKitLib.h: matching sees registered
	 * services only) -- the audio plug-ins look it up to read DtvEDIDAudio, which the thread
	 * call publishes when the read finishes. */
	registerService();
	return true;
}

void DtvEdid::stop(IOService *provider)
{
	if (fTick != nullptr) {
		(void)thread_call_cancel_wait(fTick);
	}
	IOService::stop(provider);
}

void DtvEdid::free(void)
{
	if (fTick != nullptr) {
		(void)thread_call_free(fTick);
		fTick = nullptr;
	}
	IOService::free();
}
