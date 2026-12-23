/*
 * DtvHevc.h: what DtvMetalAccelerator needs of DtvHevc (DtvHevc.cpp): the one connection type
 * the accelerator does not make by IOService's default, DTV_HEVC_CONNECT_TYPE (dtv_hevc_uapi.h).
 */
#ifndef DTVHEVC_H
#define DTVHEVC_H

#if defined(KERNEL) && defined(__cplusplus)

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

extern "C" {

/* True when the service is there (dtvhevc=1). */
bool dtv_hevc_present(void);

/*
 * The accelerator's answer for a connection of type DTV_HEVC_CONNECT_TYPE: DtvHevc makes its
 * user client and attaches it to `accelerator`.  kIOReturnUnsupported when the service is
 * absent.
 */
IOReturn dtv_hevc_new_user_client(IOService *accelerator, task_t owningTask, void *securityID,
				  OSDictionary *properties, IOUserClient **handler);
}

#endif

#endif /* DTVHEVC_H */
