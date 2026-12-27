/*
 * DtvAirKit.h: what the sources of DtvAir share (DtvAir.cpp, DtvAirWork.cpp, DtvAirPackets.cpp):
 * Apple's classes, our two over them, and the state.  DtvAir.cpp says how it works.
 *
 * Apple's IO80211Controller and IO80211InfraProtocol are declared by the headers tools/kexthdr
 * generates into build/kexts/gen/ (ADR 0020).  The rest of what is called is declared here with
 * the signatures Apple's symbols carry in macOS 27.2.1's collection: tools/prelink binds them by
 * name, and refuses a name that nothing defines.  A function that is not virtual, of a class that
 * a generated header declares, is a plain one with Apple's symbol as its asm label: `this` is its
 * first argument.  The list of them, their order and their values are Pectin's (MIT, (c) 2026
 * pectin contributors, read at 8faf196: kernel/interfaces/gen_wifi_native_boot.py and
 * drivers/wifi/wifi_native_*.cpp).
 */
#ifndef DTV_AIR_KIT_H
#define DTV_AIR_KIT_H

#include "DtvAir.h"
#include "DtvWiFiGuard.h"
#include "IO80211Controller.h"
#include "IO80211InfraProtocol.h"
#include "dtv_cyw43455.h"
#include "dtv_wcl.h"

#include <IOKit/IOEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSDictionary.h>
#include <string.h>

/* ---- Apple's classes --------------------------------------------------------------------- */

class IONetworkMedium : public OSObject
{
      public:
	static IONetworkMedium *medium(uint32_t type, uint64_t speed, uint32_t flags,
				       uint32_t index, const char *name);
	static bool addMedium(OSDictionary *dict, const IONetworkMedium *medium);
};

class IO80211WorkQueue : public IOWorkLoop
{
      public:
	static IO80211WorkQueue *workQueue();
};

class IO80211CommandGate;
class IO80211ControllerMonitor;

/* CoreCapture, where Apple's Wi-Fi logs: the pipes, a stream in each, and what reports faults. */
struct alignas(8) CCPipeOptions {
	uint8_t bytes[0x350];
};
struct alignas(8) CCStreamOptions {
	uint8_t bytes[0x358];
};
class CCPipe : public IOService
{
      public:
	static CCPipe *withOwnerNameCapacity(IOService *owner, const char *name, const char *family,
					     const CCPipeOptions *options);
};
class CCLogStream : public IOService
{
      public:
	static CCLogStream *withPipeAndName(CCPipe *pipe, const char *name,
					    const CCStreamOptions *options);
};
class CCDataStream : public IOService
{
      public:
	static CCDataStream *withPipeAndName(CCPipe *pipe, const char *name,
					     const CCStreamOptions *options);
};
class CCFaultReporter : public OSObject
{
      public:
	static CCFaultReporter *withStreamWorkloop(CCDataStream *stream, IOWorkLoop *workLoop);
};
class IO80211FaultReporter : public OSObject
{
      public:
	static IO80211FaultReporter *allocWithParams(CCFaultReporter *faults);
};

/* Skywalk: a pool of packets, the queues that macOS fills (submission) and those we fill. */
class IOSkywalkMemorySegment : public OSObject
{
      public:
	uint8_t *getVirtualAddress() const;
};
class IOSkywalkPacketBuffer : public OSObject
{
      public:
	uint32_t getBufferSize() const;
	uint32_t getDataLength() const;
	uint16_t getDataOffset() const;
	const IOSkywalkMemorySegment *getMemorySegment() const;
	size_t getMemorySegmentOffset() const;
};
class IOSkywalkPacketQueue : public IOEventSource
{
};
class IOSkywalkPacket : public OSObject
{
      public:
	IOReturn prepare(IOSkywalkPacketQueue *queue, uint64_t tag, uint32_t options);
	uint32_t getPacketBuffers(IOSkywalkPacketBuffer **buffers, uint32_t count) const;
	uint32_t getPacketBufferCount() const;
	IOReturn setDataOffsetAndLength(uint16_t offset, uint32_t length);
};
class IOSkywalkPacketBufferPool : public OSObject
{
      public:
	struct PoolOptions {
		uint32_t packets, buffers, bufferSize, buffersPerPacket, segmentSize, flags;
		const void *dma;
	};
	static IOSkywalkPacketBufferPool *withName(const char *name, OSObject *owner, uint32_t type,
						   const PoolOptions *options);
	IOReturn allocatePacket(IOSkywalkPacket **packet, uint32_t options);
	void deallocatePacket(IOSkywalkPacket *packet);
};
static_assert(sizeof(IOSkywalkPacketBufferPool::PoolOptions) == 0x20, "PoolOptions, as Apple's");
class IOSkywalkRxCompletionQueue : public IOSkywalkPacketQueue
{
      public:
	typedef uint32_t (*Action)(OSObject *, IOSkywalkRxCompletionQueue *, IOSkywalkPacket **,
				   uint32_t, void *);
	static IOSkywalkRxCompletionQueue *withPool(IOSkywalkPacketBufferPool *pool,
						    uint32_t capacity, uint32_t id, OSObject *owner,
						    Action action, void *refCon, uint32_t options);
	IOReturn enqueuePackets(IOSkywalkPacket *const *packets, uint32_t count, uint32_t options);
};
class IOSkywalkTxCompletionQueue : public IOSkywalkPacketQueue
{
      public:
	typedef uint32_t (*Action)(OSObject *, IOSkywalkTxCompletionQueue *, IOSkywalkPacket **,
				   uint32_t, void *);
	static IOSkywalkTxCompletionQueue *withPool(IOSkywalkPacketBufferPool *pool,
						    uint32_t capacity, uint32_t id, OSObject *owner,
						    Action action, void *refCon, uint32_t options);
	IOReturn enqueuePackets(IOSkywalkPacket *const *packets, uint32_t count, uint32_t options);
	void completePackets(IOSkywalkPacket **packets, uint32_t count);
};
class IOSkywalkTxSubmissionQueue : public IOSkywalkPacketQueue
{
      public:
	typedef uint32_t (*Action)(OSObject *, IOSkywalkTxSubmissionQueue *,
				   IOSkywalkPacket *const *, uint32_t, void *);
	static IOSkywalkTxSubmissionQueue *withPool(IOSkywalkPacketBufferPool *pool,
						    uint32_t capacity, uint32_t id, OSObject *owner,
						    Action action, void *refCon, uint32_t options);
};

/* IOSkywalkEthernetInterface::RegistrationInfo, 0x130 bytes that initRegistrationInfo fills. */
struct alignas(8) DtvAirRegistration {
	uint8_t bytes[0x130];
};

typedef IOReturn (*DtvAirGated)(OSObject *owner, void *, void *, void *, void *);

/* Apple's symbols, whole. */
/* clang-format off */
/* IO80211Controller::postMessage, postMessageSync, getControllerMonitor */
extern void dtvAirPostMessage(IO80211Controller *, IO80211SkywalkInterface *, uint32_t type,
			      void *bytes, size_t length, bool)
    __asm__("__ZN17IO80211Controller11postMessageEP23IO80211SkywalkInterfacejPvmb");
extern void dtvAirPostMessageSync(IO80211Controller *, IO80211SkywalkInterface *, uint32_t type,
				  void *bytes, size_t length, bool)
    __asm__("__ZN17IO80211Controller15postMessageSyncEP23IO80211SkywalkInterfacejPvmb");
extern IO80211ControllerMonitor *dtvAirMonitor(IO80211Controller *)
    __asm__("__ZN17IO80211Controller20getControllerMonitorEv");
/* IO80211ControllerMonitor::getDriverAvailable */
extern bool dtvAirMonitorAvailable(IO80211ControllerMonitor *)
    __asm__("__ZN24IO80211ControllerMonitor18getDriverAvailableEv");
/* IO80211CommandGate::runAction */
extern IOReturn dtvAirRunGated(IO80211CommandGate *, DtvAirGated, void *, void *, void *, void *)
    __asm__("__ZN18IO80211CommandGate9runActionEPFiP8OSObjectPvS2_S2_S2_ES2_S2_S2_S2_");
/* IO80211SkywalkInterface::setInterfaceRole */
extern void dtvAirSetRole(IO80211SkywalkInterface *, uint32_t role)
    __asm__("__ZN23IO80211SkywalkInterface16setInterfaceRoleEj");
/* IOSkywalkEthernetInterface::initRegistrationInfo */
extern bool dtvAirInitRegistration(IOSkywalkEthernetInterface *, DtvAirRegistration *,
				   uint32_t version, size_t bytes)
    __asm__("__ZN26IOSkywalkEthernetInterface20initRegistrationInfoEPNS_16RegistrationInfoEjm");
/* IO80211InfraInterface::registerInfraEthernetInterface */
extern IOReturn dtvAirRegister(IO80211InfraInterface *, DtvAirRegistration *,
			       IOSkywalkPacketQueue **queues, uint32_t count,
			       IOSkywalkPacketBufferPool *tx, IOSkywalkPacketBufferPool *rx)
    __asm__("__ZN21IO80211InfraInterface30registerInfraEthernetInterface"
	    "EPN26IOSkywalkEthernetInterface16RegistrationInfoEPP20IOSkywalkPacketQueuej"
	    "P25IOSkywalkPacketBufferPoolS7_");
/* clang-format on */

/* ---- Our two classes --------------------------------------------------------------------- */

/* The seven words that a slot of the generated headers takes; ours use two at most. */
#define DTV_AIR_ARGS(a1, a2)                                                                       \
	uint64_t a1, uint64_t a2, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t
#define DTV_AIR_SLOT(slot) uint64_t slot(DTV_AIR_ARGS(, )) APPLE_KEXT_OVERRIDE

/* The requests of IO80211InfraProtocol that we do not serve: the slot's number and Apple's name of
 * it, as the generated header has them.  If one moves, this does not compile. */
/* clang-format off */
#define DTV_AIR_REFUSED_SLOTS(X) \
	X(486_getTXPOWER) X(493_getPOWER_DEBUG_INFO) X(494_getHT_CAPABILITY) \
	X(496_getCHANNELS_INFO) X(497_getVHT_CAPABILITY) X(498_getROAM_PROFILE) \
	X(499_getCHIP_COUNTER_STATS) X(500_getDBG_GUARD_TIME_PARAMS) \
	X(501_getLEAKY_AP_STATS_MODE) X(502_getCOUNTRY_CHANNELS) X(503_getPRIVATE_MAC) \
	X(504_getRANGING_ENABLE) X(505_getRANGING_START) X(506_getAWDL_RSDB_CAPS) \
	X(507_getTKO_PARAMS) X(508_getTKO_DUMP) X(509_getHW_SUPPORTED_CHANNELS) \
	X(510_getBTCOEX_PROFILE) X(511_getBTCOEX_PROFILE_ACTIVE) X(512_getTRAP_INFO) \
	X(513_getTHERMAL_INDEX) X(514_getMAX_NSS_FOR_AP) X(515_getBTCOEX_2G_CHAIN_DISABLE) \
	X(516_getPOWER_BUDGET) X(517_getOFFLOAD_TCPKA_ENABLE) X(518_getRANGING_CAPS) \
	X(519_getLQM_CONFIG) X(520_getTRAP_CRASHTRACER_MINI_DUMP) X(521_getBEACON_INFO) \
	X(522_getCHIP_POWER_RANGE) X(525_getCHIP_DIAGS) X(526_getHP2P_CTRL) \
	X(527_getBSS_BLACKLIST) X(528_getTXRX_CHAIN_INFO) X(529_getMIMO_STATUS) \
	X(530_getCUR_PMK) X(531_getDYNSAR_DETAIL) X(532_getCOUNTRY_CHANNELS_INFO) \
	X(533_getLQM_SUMMARY) X(534_getSLOW_WIFI_FEATURE_ENABLED) X(535_getTIMESYNC_INFO) \
	X(536_getWCL_FW_HOT_CHANNELS) X(539_getWCL_GET_TX_BLANKING_STATUS) X(540_getHE_COUNTERS) \
	X(541_getWCL_CHANNELS_INFO) X(542_getRSN_XE) X(543_getSIB_COEX_STATUS) \
	X(545_getWCL_LOW_LATENCY_INFO_STATS) X(546_getWCL_BGSCAN_CACHE_RESULT) \
	X(547_getWCL_WNM_OFFLOAD) X(548_getWIFI_NOISE_PER_ANT) X(549_getFW_CLOCK_INFO) \
	X(550_getTIMESYNC_STATS) X(551_getSYSTEM_SLEEP_CONFIG) X(552_getSMARTCCA_OPMODE) \
	X(553_getLQM_STATISTICS) X(554_getHE_CAPABILITY) X(555_getDEVICE_ORIENTATION) \
	X(556_getACCESSORY_STATE) X(557_getP2P_DEVICE_CAPABILITY) X(558_getPOWERTABLE_VERSION) \
	X(559_getMCS_HE) X(560_getMCS_BE) X(561_getROAM_SLEEP_HISTORY) X(563_setCHANNEL) \
	X(565_setTXPOWER) X(566_setRATE) X(567_setIBSS_MODE) X(568_setAP_MODE) X(569_setIE) \
	X(570_setWOW_TEST) X(571_setCLEAR_PMKSA_CACHE) X(572_setVIRTUAL_IF_CREATE) \
	X(573_setHT_CAPABILITY) X(575_setOFFLOAD_NDP) X(576_setGAS_REQ) X(577_setVHT_CAPABILITY) \
	X(578_setROAM_PROFILE) X(579_setDBG_GUARD_TIME_PARAMS) X(580_setLEAKY_AP_STATS_MODE) \
	X(581_setPRIVATE_MAC) X(582_setRESET_CHIP) X(583_setCRASH) X(584_setRANGING_ENABLE) \
	X(585_setRANGING_START) X(586_setRANGING_AUTHENTICATE) X(587_setTKO_PARAMS) \
	X(588_setBTCOEX_PROFILE) X(589_setBTCOEX_PROFILE_ACTIVE) X(590_setTHERMAL_INDEX) \
	X(591_setBTCOEX_2G_CHAIN_DISABLE) X(592_setPOWER_BUDGET) X(593_setOFFLOAD_TCPKA_ENABLE) \
	X(594_setLQM_CONFIG) X(595_setDYNAMIC_RSSI_WINDOW_CONFIG) \
	X(596_setUSB_HOST_NOTIFICATION) X(597_setHP2P_CTRL) X(599_setSET_PROPERTY) \
	X(600_setROAM_CACHE_UPDATE) X(602_setREALTIME_QOS_MSCS) X(604_setWCL_REASSOC) \
	X(605_setWCL_SET_ROAM_LOCK) X(606_setWCL_LEGACY_ROAM_PROFILE_CONFIG) \
	X(607_setWCL_ROAM_PROFILE_CONFIG) X(608_setWCL_ROAM_USER_CACHE) X(613_setWCL_TRIGGER_CC) \
	X(618_setWCL_SET_SCAN_HOME_AWAY_TIME) X(619_setVOICE_IND_STATE) X(620_setRSN_XE) \
	X(621_setMWS_ACCESSORY_POWER_LIMIT_WIFI_ENH) X(622_setWCL_ULOFDMA_STATE) \
	X(623_setWCL_ACTION_FRAME) X(624_setGAS_ABORT) X(625_setOS_FEATURE_FLAGS) \
	X(626_setDHCP_RENEWAL_DATA) X(627_setBATTERY_POWERSAVE_CONFIG) X(628_setMIMO_CONFIG) \
	X(629_setWCL_CONFIG_BG_MOTIONPROFILE) X(630_setWCL_CONFIG_BG_NETWORK) \
	X(631_setWCL_CONFIG_BGSCAN) X(632_setWCL_CONFIG_BG_PARAMS) X(633_setPOWER_PROFILE) \
	X(634_setHEARTBEAT) X(635_setINTERFACE_SETTING) X(636_setBYPASS_TX_POWER_CAP) \
	X(637_setFACETIME_WIFICALLING_PARAMS) X(639_setWCL_WNM_OPS) X(640_setWCL_WNM_OFFLOAD) \
	X(641_setWCL_LIMITED_AGGREGATION) X(642_setWCL_BCN_MUTE_CONFIG) \
	X(643_setEAP_FILTER_CONFIG) X(644_setWOW_LOW_POWER_MODE) X(645_setDUAL_POWER_MODE) \
	X(647_setVIRTUAL_IF_STATE) X(648_setWCL_ASSOCIATED_SLEEP) X(649_setCONGESTION_CTRL_IND) \
	X(650_setSTAND_ALONE_MODE_STATE) X(651_setIPV6_PARAMS) X(652_setINFRA_ENUMERATED) \
	X(653_setLMTPC_CONFIG) X(654_setTRAFFIC_ENG_PARAMS) X(655_setLE_SCAN_PARAM) \
	X(656_setTIMESYNC_GPIO) X(657_setHOST_CLOCK_INFO) X(658_setFW_CLOCK_SOURCE) \
	X(659_setTIMESYNC_TX_POLICY) X(660_setTIMESYNC_RX_POLICY) X(661_setTIMESTAMPING_EN) \
	X(662_setWCL_SOI_CONFIG) X(663_setMWS_TIME_SHARING_WIFI_ENH) \
	X(664_setMWS_WIFI_TYPE_7_BITMAP_WIFI_ENH) X(665_setMWS_COEX_BITMAP_WIFI_ENH) \
	X(666_setMWS_DISABLE_OCL_BITMAP_WIFI_ENH) X(667_setMWS_RFEM_CONFIG_WIFI_ENH) \
	X(668_setMWS_ASSOC_PROTECTION_BITMAP_WIFI_ENH) X(669_setMWS_SCAN_FREQ_WIFI_ENH) \
	X(670_setMWS_SCAN_FREQ_MODE_WIFI_ENH) X(671_setMWS_CONDITION_ID_BITMAP_WIFI_ENH) \
	X(672_setMWS_ANTENNA_SELECTION_WIFI_ENH) X(673_setNDD_REQ) X(674_setDBRG_ENTROPY) \
	X(675_setSDB_ENABLE) X(676_setBTCOEX_EXT_PROFILE) X(677_setDEVICE_ORIENTATION) \
	X(678_setACCESSORY_STATE) X(679_setOS_ELIGIBILITY) X(680_setTX_MODE_CONFIG) \
	X(681_setELNA_POWER_GAIN) X(682_setBW_CHANGE) X(683_setRC2_BT_COEX_PARAM)
/* clang-format on */

class DtvAirController : public IO80211Controller
{
	OSDeclareDefaultStructors(DtvAirController);

      public:
	struct DtvAir *fAir = nullptr;

	IOWorkLoop *getWorkLoop() const APPLE_KEXT_OVERRIDE;
	DTV_AIR_SLOT(__kexthdr_slot_362); /* getHardwareAddress(IOEthernetAddress *) */
	DTV_AIR_SLOT(__kexthdr_pure_400_isCommandProhibited);
	DTV_AIR_SLOT(__kexthdr_slot_401); /* createWorkQueue() */
	DTV_AIR_SLOT(__kexthdr_slot_403); /* getWorkQueue() */
	DTV_AIR_SLOT(__kexthdr_pure_409_handleCardSpecific);
	DTV_AIR_SLOT(__kexthdr_pure_414_getDRIVER_VERSION);
	DTV_AIR_SLOT(__kexthdr_pure_415_getHARDWARE_VERSION);
	DTV_AIR_SLOT(__kexthdr_pure_416_getCARD_CAPABILITIES);
	DTV_AIR_SLOT(__kexthdr_pure_417_getPOWER);
	DTV_AIR_SLOT(__kexthdr_pure_418_setPOWER);
	DTV_AIR_SLOT(__kexthdr_pure_419_getCOUNTRY_CODE);
	DTV_AIR_SLOT(__kexthdr_pure_420_setCOUNTRY_CODE);
	DTV_AIR_SLOT(__kexthdr_pure_421_setGET_DEBUG_INFO);
	DTV_AIR_SLOT(__kexthdr_pure_430_getLogger);
	DTV_AIR_SLOT(__kexthdr_pure_438_getFaultReporterFromDriver);
};

class DtvAirStation : public IO80211InfraProtocol
{
	OSDeclareDefaultStructors(DtvAirStation);

      public:
	struct DtvAir *fAir = nullptr;

	IOWorkLoop *getWorkLoop() const APPLE_KEXT_OVERRIDE;
	DTV_AIR_SLOT(__kexthdr_slot_272); /* enable(unsigned int) */
	DTV_AIR_SLOT(__kexthdr_slot_273); /* disable(unsigned int) */
	DTV_AIR_SLOT(__kexthdr_slot_421); /* isCommandProhibited(int) */
	DTV_AIR_SLOT(__kexthdr_slot_429); /* getLogger() */
	DTV_AIR_SLOT(__kexthdr_slot_442); /* getRxCompQueue() */
	DTV_AIR_SLOT(__kexthdr_slot_443); /* getTxCompQueue() */
	DTV_AIR_SLOT(__kexthdr_slot_444); /* getTxSubQueue(apple80211_wme_ac) */
	DTV_AIR_SLOT(__kexthdr_slot_445); /* getTxPacketPool() */
	DTV_AIR_SLOT(__kexthdr_slot_446); /* getRxPacketPool() */
	DTV_AIR_SLOT(__kexthdr_slot_449); /* getNumTxQueues() */

	DTV_AIR_SLOT(__kexthdr_pure_483); /* setMacAddress(ether_addr *) */
	DTV_AIR_SLOT(__kexthdr_pure_484_getCHANNEL);
	DTV_AIR_SLOT(__kexthdr_pure_485_getPOWERSAVE);
	DTV_AIR_SLOT(__kexthdr_pure_487_getRATE);
	DTV_AIR_SLOT(__kexthdr_pure_488_getOP_MODE);
	DTV_AIR_SLOT(__kexthdr_pure_489_getRSSI);
	DTV_AIR_SLOT(__kexthdr_pure_490_getSUPPORTED_CHANNELS);
	DTV_AIR_SLOT(__kexthdr_pure_491_getGUARD_INTERVAL);
	DTV_AIR_SLOT(__kexthdr_pure_492_getMCS);
	DTV_AIR_SLOT(__kexthdr_pure_495_getMCS_VHT);
	DTV_AIR_SLOT(__kexthdr_pure_523_getNSS);
	DTV_AIR_SLOT(__kexthdr_pure_524_getHW_ADDR);
	DTV_AIR_SLOT(__kexthdr_pure_537_getWCL_BSS_INFO);
	DTV_AIR_SLOT(__kexthdr_pure_538_getWCL_TRAFFIC_COUNTERS);
	DTV_AIR_SLOT(__kexthdr_pure_544_getWCL_EXTENDED_BSS_INFO);
	DTV_AIR_SLOT(__kexthdr_pure_562_setCIPHER_KEY);
	DTV_AIR_SLOT(__kexthdr_pure_603_setWCL_LEAVE_NETWORK);
	DTV_AIR_SLOT(__kexthdr_pure_609_setWCL_SCAN_ABORT);
	DTV_AIR_SLOT(__kexthdr_pure_612_setWCL_JOIN_ABORT);
	DTV_AIR_SLOT(__kexthdr_pure_614_setWCL_SCAN_REQ);
	DTV_AIR_SLOT(__kexthdr_pure_615_setWCL_ASSOCIATE);
	DTV_AIR_SLOT(__kexthdr_pure_617_setWCL_LINK_UP_DONE);

	/* Taken and not acted on: macOS wants them to succeed (Pectin's list). */
	DTV_AIR_SLOT(__kexthdr_pure_564_setPOWERSAVE);
	DTV_AIR_SLOT(__kexthdr_pure_574_setOFFLOAD_ARP);
	DTV_AIR_SLOT(__kexthdr_pure_598_setBSS_BLACKLIST);
	DTV_AIR_SLOT(__kexthdr_pure_601_setPM_MODE);
	DTV_AIR_SLOT(__kexthdr_pure_610_setWCL_REAL_TIME_MODE);
	DTV_AIR_SLOT(__kexthdr_pure_611_setWCL_ARP_MODE);
	DTV_AIR_SLOT(__kexthdr_pure_616_setWCL_QOS_PARAMS);
	DTV_AIR_SLOT(__kexthdr_pure_638_setIPV4_PARAMS);
	DTV_AIR_SLOT(__kexthdr_pure_646_setWCL_UPDATE_FAST_LANE);

#define DTV_AIR_DECLARE(slot) DTV_AIR_SLOT(__kexthdr_pure_##slot);
	DTV_AIR_REFUSED_SLOTS(DTV_AIR_DECLARE)
#undef DTV_AIR_DECLARE
};

/* ---- The state --------------------------------------------------------------------------- */

#define DTV_AIR_TX_QUEUES 4u /* one per access category */
#define DTV_AIR_TX_RING 128u /* a power of 2: the counts run free */
#define DTV_AIR_NETWORKS 64u
#define DTV_AIR_RSN_MAX 257u /* dtv_wcl_extended_bss */

/* A network that a scan heard, all of it: the beacon is written when it is posted. */
struct DtvAirNetwork {
	uint32_t scan;		/* DtvAir.scans + 1 as it was heard last; 0: an empty place */
	struct dtv_wcl_bss bss; /* its two pointers are set when it is used */
	uint8_t ssid[DTV_CYW_SSID_MAX];
	uint8_t ies[DTV_WCL_IE_MAX];
};

/*
 * What of WPA3 macOS is told: the boot argument dtvwifi_sae, when the firmware does it.
 *   0  nothing of it, whatever the firmware does: the card is one of WPA2;
 *   1  the default: the card has SAE, and a network that takes both is shown as one of WPA2;
 *   2  the same, and such a network is shown as it is, which has macOS join it by SAE.
 */
enum DtvAirSae { kDtvAirSaeOff = 0, kDtvAirSaeAlone = 1, kDtvAirSaeWhole = 2 };

/* What macOS was last told of the association. */
enum DtvAirPhase { kDtvAirIdle = 0, kDtvAirJoining, kDtvAirAssociated, kDtvAirConnected };

/* All of it is zeroed by dtv_air_create. */
struct DtvAir {
	void (*wake)(void *ctx);
	void *wakeCtx;
	struct dtv_cyw43455 *core;
	enum DtvAirSae sae;	/* set before anything of ours is published, and never after */
	uint8_t cardAddress[6]; /* the card's own, whatever address the station uses */

	/* ---- Apple's objects: made and undone by DtvAir.cpp on the core's thread ---- */
	IOService *provider;
	DtvAirController *controller;
	DtvAirStation *station;
	IOWorkLoop *baseLoop;
	IO80211WorkQueue *workQueue;
	IO80211CommandGate *gate; /* the controller's: not retained */
	CCPipe *logPipe, *faultPipe;
	CCLogStream *logStream;
	CCDataStream *faultStream;
	IO80211FaultReporter *faults;
	IOSkywalkPacketBufferPool *pool;
	IOSkywalkRxCompletionQueue *rxDone;
	IOSkywalkTxCompletionQueue *txDone;
	IOSkywalkTxSubmissionQueue *submission[DTV_AIR_TX_QUEUES];
	bool controllerAttached, controllerStarted, stationAttached, stationStarted, linked;
	bool logPipeStarted, logStreamStarted, faultPipeStarted, faultStreamStarted;
	volatile bool queuesEnabled;

	/* ---- under lock: macOS's threads ask, the core's thread carries out ---- */
	IOLock *lock;
	volatile bool accepting; /* from just before the publication to the stop; not while the
				  * card is started again */
	bool radioUp;		 /* as macOS wants it */
	bool powerPending, powerTarget, announcePending;
	bool countryPending, addressPending;
	char countryAsked[2];
	uint8_t address[6]; /* the station's, as macOS asked for it last */
	bool scanPending, scanRunning;
	uint32_t scanEnd; /* not 0: the scan ends now, with that status */
	bool joinPending, leavePending, abortPending;
	bool havePmk;
	uint8_t pmk[DTV_WPA2_PMK_BYTES]; /* the last one given: macOS may join again without it; a
					  * password for SAE is in its request alone */
	uint8_t scanRequest[DTV_WCL_SCAN_BYTES];
	uint8_t joinRequest[DTV_WCL_ASSOCIATE_BYTES];
	enum DtvAirPhase phase; /* written by the core's thread alone, which reads it bare */
	/* what the getters answer */
	struct dtv_wcl_channels channels; /* written by the core's thread alone */
	bool associated, connected;
	bool band5g;
	uint16_t chanspec;
	int16_t rssi, noise; /* 0: not known */
	uint32_t mbps, nrate;
	uint32_t beaconLen, rsnLen;
	uint8_t beacon[DTV_WCL_BEACON_MAX];
	uint8_t rsn[DTV_AIR_RSN_MAX];
	/* the packets that wait to be sent, macOS's until they are completed */
	IOSkywalkPacket *txRing[DTV_AIR_TX_RING];
	uint32_t txHead, txTail;

	/* ---- the core's thread alone ---- */
	uint8_t bssid[6];  /* the access point, joining or joined */
	uint8_t radioAsks; /* how many times the radio was asked to come on, and is not yet */
	uint32_t countries;
	uint32_t scans; /* how many of macOS's were started */
	bool scanPosted;
	uint32_t scanBase; /* the core's count of scans, before ours ended */
	uint64_t scanSinceUs;
	struct dtv_wcl_scan scanView; /* points inside scan */
	uint16_t chanspecs[DTV_CYW_SCAN_CHANNELS];
	uint32_t chanspecCount;
	uint32_t namesAsked; /* by that scan, on the air */
	uint8_t scan[DTV_WCL_SCAN_BYTES];
	uint8_t join[DTV_WCL_ASSOCIATE_BYTES];
	uint8_t event[DTV_WCL_BEACON_MAX];
	uint8_t answer[1536];	       /* the firmware's channel list */
	struct dtv_wcl_channels found; /* and what it says */
	struct DtvAirNetwork networks[DTV_AIR_NETWORKS];
	struct dtv_wcl_sae_tries saeTries; /* a name that WPA3 does not work with */
	uint64_t reportedUs, reportedTx, reportedRx;
	/* the packets; the two counts are read by macOS's threads, one word at a time */
	struct DtvWiFiGuard guard;
	uint64_t txPackets, rxPackets, txDropped, rxDropped;
	uint32_t txLen; /* the head packet's frame is in txFrame, judged, and waits for a credit */
	uint8_t txFrame[DTV_CYW_DATA_MAX];
};

/* ---- Shared by the sources --------------------------------------------------------------- */

static inline void dtvAirPut32(uint8_t *bytes, uint32_t offset, uint32_t value)
{
	memcpy(bytes + offset, &value, sizeof(value));
}

static inline uint32_t dtvAirGet32(const uint8_t *bytes, uint32_t offset)
{
	uint32_t value;

	memcpy(&value, bytes + offset, sizeof(value));
	return value;
}

/* A wipe that the compiler cannot drop. */
static inline void dtvAirWipe(void *bytes, size_t length)
{
	(void)memset_s(bytes, length, 0, length);
}

static inline bool dtvAirUnicast(const uint8_t address[6])
{
	return (address[0] & 1u) == 0u &&
	       (address[0] | address[1] | address[2] | address[3] | address[4] | address[5]) != 0u;
}

/* DtvAir.cpp */
void dtvAirPublish(struct DtvAir *air, bool available); /* DTV_WCL_MSG_DRIVER_AVAILABLE */

/* DtvAirWork.cpp */
bool dtvAirReadChannels(struct DtvAir *air); /* false, and what was known stays */
void dtvAirPost(struct DtvAir *air, uint32_t type, void *payload, size_t bytes);

/* DtvAirPackets.cpp: the steps of the start and of the rollback, then the passes. */
bool dtvAirMakeQueues(struct DtvAir *air);
bool dtvAirDescribe(struct DtvAir *air, DtvAirRegistration *info);
IOReturn dtvAirRegisterQueues(struct DtvAir *air, DtvAirRegistration *info);
void dtvAirEnableQueues(struct DtvAir *air, bool enable);
void dtvAirDropQueues(struct DtvAir *air);
void dtvAirTransmit(struct DtvAir *air);
void dtvAirDropPackets(struct DtvAir *air);

#endif /* DTV_AIR_KIT_H */
