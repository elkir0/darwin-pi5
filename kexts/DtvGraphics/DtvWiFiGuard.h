/*
 * DtvWiFiGuard.h: the network guard (dtv_netguard.h) as both interfaces of the Wi-Fi card put it
 * in front of their frames: DtvWiFiInterface (dtvwifi=1) and DtvAir (dtvwifi=2).  One mode, read
 * once from dtvnet_open (DtvEthArg.h), one count per reason, the same lines in the log.
 *
 * Every frame, in and out, passes here before it moves; the caller frees or completes a refused
 * one.  The two directions keep counters of their own: each is called from one thread at a time,
 * or under the caller's lock.
 *
 * Plain static inline functions in a header, included by the sources of one kext.
 */
#ifndef DTV_WIFI_GUARD_H
#define DTV_WIFI_GUARD_H

#include "DtvEthArg.h"
#include "dtv_netguard.h"

#include <IOKit/IOLib.h>
#include <stdint.h>

/* All zeros is a guard in the strictest mode, before dtvWiFiGuardBegin. */
struct DtvWiFiGuard {
	int mode; /* enum dtv_netguard_mode */
	uint64_t dropRx, dropTx;
	uint64_t dropRxByVerdict[DTV_NETGUARD_VERDICT_COUNT];
	uint64_t dropTxByVerdict[DTV_NETGUARD_VERDICT_COUNT];
};

/* Whether n is 1, 10, 100...: what is counted is logged by decade. */
static inline bool dtvWiFiDecade(uint64_t n)
{
	while (n >= 10u && n % 10u == 0u) {
		n /= 10u;
	}
	return n == 1u;
}

static inline void dtvWiFiCountDecade(uint64_t *counter, const char *what)
{
	uint64_t n = ++*counter;

	if (dtvWiFiDecade(n)) {
		IOLog("dtv wifi: %s: %llu in all\n", what, (unsigned long long)n);
	}
}

/* Reads dtvnet_open (0 local, 1 open, 2 web; any other value is 0) and says the mode. */
static inline void dtvWiFiGuardBegin(struct DtvWiFiGuard *guard)
{
	guard->mode = dtvNetGuardMode();
	if (guard->mode == DTV_NETGUARD_MODE_OPEN) {
		IOLog("dtv wifi: network guard mode=%s (dtvnet_open=1): OFF, every frame may "
		      "pass\n",
		      dtv_netguard_mode_name(guard->mode));
	} else if (guard->mode == DTV_NETGUARD_MODE_WEB) {
		IOLog("dtv wifi: network guard mode=%s (dtvnet_open=2): local + global unicast, "
		      "Apple networks and DNS guarded\n",
		      dtv_netguard_mode_name(guard->mode));
	} else {
		IOLog("dtv wifi: network guard mode=%s (dtvnet_open=0): local frames only "
		      "(dtvnet_open=2 for web, 1 for open)\n",
		      dtv_netguard_mode_name(guard->mode));
	}
}

/* Judges one whole Ethernet frame; false: it goes no further, and is counted. */
static inline bool dtvWiFiGuardPasses(struct DtvWiFiGuard *guard, const uint8_t *frame,
				      uint32_t len, bool out)
{
	int verdict = dtv_netguard_verdict(frame, len, out ? 1 : 0, guard->mode);
	uint64_t *byVerdict = out ? guard->dropTxByVerdict : guard->dropRxByVerdict;

	if (verdict == DTV_NETGUARD_PASS) {
		return true;
	}
	(*(out ? &guard->dropTx : &guard->dropRx))++;
	if (verdict >= 0 && verdict < DTV_NETGUARD_VERDICT_COUNT) {
		uint64_t n = ++byVerdict[verdict];

		if (dtvWiFiDecade(n)) {
			IOLog("dtv wifi: %s frame refused by guard (%s): %llu in all\n",
			      out ? "sent" : "received", dtv_netguard_reason(verdict),
			      (unsigned long long)n);
		}
	}
	return false;
}

#endif /* DTV_WIFI_GUARD_H */
