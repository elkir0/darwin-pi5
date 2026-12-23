/*
 * DtvMetalAccelerator: the IOAccelerator macOS 13.5's Metal looks for (ADR 0018 point 2,
 * Q119).  SkyLight's dispatch_once initialiser calls MTLCopyAllDevicesWithObserver, waits
 * 30 s, logs "No suitable Metal devices present after 30 seconds." and aborts; Metal matches
 * services conforming to IOAccelerator and reads MetalPluginName / MetalPluginClassName from
 * the service (read in SkyLight 13.5, m5-v22b).  The personalities of
 * kexts/DtvGraphics/Info.plist carry both properties.
 *
 * Apple's IOAccelerator (com.apple.iokit.IOGraphicsFamily) is a marker class of 0x88 bytes
 * with no virtual of its own: IOService's 272 slots, no pure slot and no override of its own,
 * in macOS 27.2.1's collection kc-vma2-27.2.1.bin as in 13.5's kc-vma2.bin, so this class
 * ports unchanged.  Its declaration is generated into build/kexts/gen/IOAccelerator.h by
 * tools/kexthdr at build time (ADR 0020) and is never committed.  The class adds no data
 * member: the generated parent is padded to Apple's exact size.
 *
 * The HEVC decoder's connection is made here too: a client that opens this accelerator with the
 * type DTV_HEVC_CONNECT_TYPE gets DtvHevcUserClient (DtvHevc.cpp, dtv_hevc_uapi.h) -- the
 * accelerator is where Apple's Sandbox lets a program open a client (ADR 0023) --, and every
 * other type goes to IOAccelerator::newUserClient unchanged (the kernel's DtvV3DUserClient).
 */
#include "DtvHevc.h"
#include "IOAccelerator.h"
#include "dtv_hevc_uapi.h"

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

class DtvMetalAccelerator : public IOAccelerator
{
	OSDeclareDefaultStructors(DtvMetalAccelerator);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
	    IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(DtvMetalAccelerator, IOAccelerator);

bool
DtvMetalAccelerator::start(IOService *provider)
{
	IOLog("DtvMetalAccelerator: start\n");
	bool started = IOAccelerator::start(provider);
	/*
	 * Where the Metal plug-in lives, on the macOS route (ADR 0023).  Metal opens
	 * /System/Library/Extensions/<MetalPluginName>.bundle: it builds that path from the fixed
	 * prefix and the property, and searches nothing else.  On 13.5 the volume System carries
	 * our DtvMetal.bundle and the personality's "DtvMetal" resolves under the prefix.  On the
	 * macOS 27 route the volume System is Apple's and read only, so the bundle is placed on the
	 * volume Data at /Library/Extensions/DtvMetal.bundle; /Library is one of Data's firmlinks
	 * (ADR 0023), so the same file answers there.  A name of "DtvMetal" left Metal looking
	 * under the read-only prefix and found no device, hence the relative walk: from
	 * /System/Library/Extensions/, three ".." reach /, and the rest is /Library's path.
	 * The name is set here, in the kernel, from the boot argument dtvmetal_plugin=data, before
	 * the service is registered and before the properties are read back below; no user-space
	 * entry -- no edit of the registry, no file of ours on System -- is involved.
	 */
	char pluginArg[16] = {};
	if (PE_parse_boot_argn("dtvmetal_plugin", pluginArg, sizeof(pluginArg))
	    && strcmp(pluginArg, "data") == 0) {
		setProperty("MetalPluginName", "../../../Library/Extensions/DtvMetal");
		IOLog("DtvMetalAccelerator: MetalPluginName ../../../Library/Extensions/DtvMetal "
		    "(dtvmetal_plugin=data, ADR 0023)\n");
	}
	/*
	 * dtvgl=1, off by default: OpenGL's renderer over Metal.  CGL lists a hardware renderer for an
	 * IOAccelerator that names its bundle in IOGLBundleName, as every Apple GPU's accelerator does
	 * ("AppleMetalOpenGLRenderer", which runs OpenGL on the process's Metal device); without it the
	 * board offers only "Apple Software Renderer" (m27-hw-80).  With it, and dtvmetal_apple5= naming
	 * the program, a context on the V3D clears but draws nothing: the renderer makes its functions
	 * with -newFunctionWithGLCoreIR:inputsDescription:functionType:, Apple's own IR, which the Metal
	 * plug-in cannot read (m27-hw-82).  So it stays off, and a program without it keeps the software
	 * renderer, which draws.
	 */
	int gl = 0;
	if (PE_parse_boot_argn("dtvgl", &gl, sizeof(gl)) && gl == 1) {
		setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
		IOLog("DtvMetalAccelerator: IOGLBundleName AppleMetalOpenGLRenderer (dtvgl=1)\n");
	}
	/*
	 * The GPU's client can be opened here too, with a type of its own (tools/gpu/dtvdrm/dtv_v3d_abi.h): the
	 * Sandbox lets a program open the clients of an IOAccelerator, and no service named DtvV3D (ADR 0023).
	 * IOService::newUserClient() makes the client of this class, which the kernel defines.
	 */
	setProperty("IOUserClientClass", "DtvV3DUserClient");
	OSString *pluginName = OSDynamicCast(OSString, getProperty("MetalPluginName"));
	OSString *pluginClass = OSDynamicCast(OSString, getProperty("MetalPluginClassName"));
	IOLog("DtvMetalAccelerator: IOAccelerator::start %d, MetalPluginName %s, "
	    "MetalPluginClassName %s\n", started,
	    pluginName ? pluginName->getCStringNoCopy() : "(none)",
	    pluginClass ? pluginClass->getCStringNoCopy() : "(none)");
	registerService();
	return true;
}

/* Only the HEVC decoder's type is ours; anything else is IOService's default, unchanged. */
IOReturn
DtvMetalAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	if (type == DTV_HEVC_CONNECT_TYPE) {
		return dtv_hevc_new_user_client(this, owningTask, securityID, properties, handler);
	}
	return IOAccelerator::newUserClient(owningTask, securityID, type, properties, handler);
}
