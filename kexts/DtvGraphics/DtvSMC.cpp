/*
 * DtvSMC.cpp: AppleSMC, the SMC service this machine does not have, over the core dtv_smc.c
 * (see dtv_smc.h and dtv_smc.c for the wire protocol, its sources, and the two places this
 * Mac's libSMC contradicts Project Malum: the result byte 0xb8 that SMCGetKeyFromIndex turns
 * into -4, and the 168-byte structure).
 *
 * The class is called AppleSMC -- not DtvSMC -- because libSMC finds the service by CLASS
 * NAME: _SMCOpenConnectionWithDefaultService (this Mac's /usr/lib/libSMC.dylib arm64e,
 * 0x1958CCB28) calls IOMainPort(kIOMainPortDefault, &mainPort), IOServiceMatching("AppleSMC")
 * -- the string lives at 0x1959AAB8A -- IOServiceGetMatchingService(mainPort, that), then
 * SMCOpenConnection(service).  IOServiceMatching matches the class name and its superclasses,
 * so the class itself must be named AppleSMC.  Apple's own kext of that name
 * (com.apple.driver.AppleSMC) is not in our collection (kc-vma2-27.2.1.bin) and not in the
 * prelinked closure, so the name is free on this machine; were it ever to enter the closure,
 * two classes of one name would collide and this would have to be rethought.
 *
 * Off by default: without the boot argument dtvsmc=1 this start() logs nothing and returns
 * false; a value that is not exactly "1" logs one line and returns false.
 *
 * The user client is AppleSMCClient, Apple's own name again: the Sandbox profiles of macOS that
 * let a daemon open the SMC say (iokit-user-client-class "AppleSMCClient") -- WindowServer's,
 * PerfPowerServices', frameworks.sb.  Under another name they were all refused, and
 * PerfPowerServices went through 2^32 keys (m27-hw-149).  The personality's IOUserClientClass
 * names it (and start() sets it again, so the property is there whatever the personality
 * merging does), so IOService's default newUserClient instantiates it on IOServiceOpen.  Its
 * externalMethod
 * answers the selectors libSMC uses -- 0 (open) and 1 (close) as scalar calls, answered with
 * success (_SMCOpenAppleSMC 0x1958CC2F8, _SMCCloseAppleSMC 0x1958CC6BC) -- and 2, the struct
 * call (_SMCKextCall 0x1958CC744: selector 2, 168-byte structures both ways), checking every
 * size before reading anything.
 *
 * Nothing here waits in start(): the first firmware call happens on the first read, and the
 * core's cache lets the firmware be asked at most once a second.  The fan is never touched:
 * the ops' fan call is DtvFan's export dtv_fan_shared_reading (dtv_fan.h), which copies what
 * DtvFan already knows -- if dtvfan is off there is no fan key.
 *
 * Apple's IOService and IOUserClient are the only parents: these classes have no Apple parent
 * to declare.  The log strings keep at least one constant in __TEXT: ld -kext -segaddr
 * asserts when __TEXT is empty (ADR 0020).
 */
#include "DtvPlatform.h"
#include "dtv_fan.h"
#include "dtv_smc.h"

#include <IOKit/IOKitKeysPrivate.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>

class AppleSMC : public IOService
{
	OSDeclareDefaultStructors(AppleSMC);

	struct dtv_smc_state fSmc = {};
	/* One request at a time: each program that opens the service has a user client of its own,
	 * and the temperature they share is kept in fSmc.  A mutex: the firmware call inside may
	 * sleep. */
	IOLock *fLock = nullptr;

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	/* dtv_smc_handle for AppleSMCClient::externalMethod, one caller at a time. */
	int handle(const uint8_t *req, size_t reqBytes, uint8_t *ans, size_t ansBytes);
};

class AppleSMCClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleSMCClient);

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
				IOExternalMethodDispatch *, OSObject *, void *) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleSMC, IOService);
OSDefineMetaClassAndStructors(AppleSMCClient, IOUserClient);

/* --- The ops the core sees ------------------------------------------------------------------ */

static int smcFwProperty(void *ctx, uint32_t tag, void *value, uint32_t bytes)
{
	(void)ctx;
	return dtv_platform_fw_property(tag, value, bytes);
}

static uint32_t smcNowMs(void *ctx)
{
	uint64_t ns = 0;

	(void)ctx;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (uint32_t)(ns / 1000000ull);
}

/* The fan, as DtvFan knows it (its export): never the tachometer register a second time. */
static void smcFan(void *ctx, bool *present, bool *speed_known, uint32_t *rpm)
{
	(void)ctx;
	dtv_fan_shared_reading(present, speed_known, rpm);
}

/* The core's lines, each already beginning with "dtv smc: ". */
static void smcLog(void *ctx, const char *fmt, ...)
{
	va_list ap;
	char line[256];

	(void)ctx;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	IOLog("%s", line);
}

/* --- AppleSMC -------------------------------------------------------------------------------- */

bool AppleSMC::start(IOService *provider)
{
	static const struct dtv_smc_ops kOps = {smcFwProperty, smcNowMs, smcFan, smcLog};
	char arg[16] = {};

	/* OFF BY DEFAULT: without dtvsmc= nothing is logged and start() fails, as a driver
	 * that has no device here would. */
	if (!PE_parse_boot_arg_str("dtvsmc", arg, sizeof(arg))) {
		return false;
	}
	if (arg[0] != '1' || arg[1] != '\0') {
		IOLog("dtv smc: dtvsmc=%s is not 1: off\n", arg);
		return false;
	}
	if (!IOService::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	if (fLock == nullptr) {
		IOLog("dtv smc: no lock: off\n");
		return false;
	}
	/* The user client class, so the default newUserClient finds it even if the
	 * personality's property did not reach the registry entry. */
	setProperty("IOUserClientClass", "AppleSMCClient");
	dtv_smc_init(&fSmc, &kOps, this);
	registerService();
	IOLog("dtv smc: AppleSMC up: the die temperature under Malum's names, and the fan "
	      "while DtvFan runs\n");
	return true;
}

void AppleSMC::free(void)
{
	if (fLock != nullptr) {
		IOLockFree(fLock);
		fLock = nullptr;
	}
	IOService::free();
}

int AppleSMC::handle(const uint8_t *req, size_t reqBytes, uint8_t *ans, size_t ansBytes)
{
	int rc;

	IOLockLock(fLock);
	rc = dtv_smc_handle(&fSmc, req, reqBytes, ans, ansBytes);
	IOLockUnlock(fLock);
	return rc;
}

/* --- AppleSMCClient -------------------------------------------------------------------------- */

/* The same locking as DtvWiFiUserClient: one call at a time on one connection. */
bool AppleSMCClient::start(IOService *provider)
{
	if (!IOUserClient::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanTrue);
	return true;
}

IOReturn AppleSMCClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

IOReturn AppleSMCClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
					IOExternalMethodDispatch *, OSObject *, void *)
{
	AppleSMC *owner;
	uint8_t in[DTV_SMC_WIRE_BYTES];
	uint8_t out[DTV_SMC_WIRE_BYTES];
	size_t inBytes, outBytes;
	int rc;

	if (arguments == nullptr || isInactive()) {
		return kIOReturnNotAttached;
	}
	/* The scalar calls libSMC makes on open and close: selectors 0 and 1, no structure. */
	if (selector == 0u || selector == 1u) {
		return kIOReturnSuccess;
	}
	if (selector != 2u) {
		return kIOReturnUnsupported;
	}
	owner = OSDynamicCast(AppleSMC, getProvider());
	if (owner == nullptr) {
		return kIOReturnNotAttached;
	}
	/* Every size checked before anything is read. */
	if (arguments->structureInput == nullptr || arguments->structureOutput == nullptr ||
	    arguments->structureInputSize < DTV_SMC_REQ_MIN ||
	    arguments->structureOutputSize < DTV_SMC_ANS_MIN) {
		return kIOReturnBadArgument;
	}
	/* Work on at most the wire's 168 bytes, so a larger offer is neither read past nor
	 * copied back past what was written (structureOutputSize is set to what was written). */
	inBytes = arguments->structureInputSize;
	if (inBytes > DTV_SMC_WIRE_BYTES) {
		inBytes = DTV_SMC_WIRE_BYTES;
	}
	outBytes = arguments->structureOutputSize;
	if (outBytes > DTV_SMC_WIRE_BYTES) {
		outBytes = DTV_SMC_WIRE_BYTES;
	}
	memset(in, 0, sizeof(in));
	memcpy(in, arguments->structureInput, inBytes);
	rc = owner->handle(in, inBytes, out, outBytes);
	if (rc != 0) {
		return kIOReturnBadArgument;
	}
	memcpy(arguments->structureOutput, out, outBytes);
	arguments->structureOutputSize = (uint32_t)outBytes; /* at most the wire's 168 bytes */
	return kIOReturnSuccess;
}
