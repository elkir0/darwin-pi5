/*
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2, media/hevc/src/kern_v3d.c);
 * SPDX-License-Identifier: MIT
 *
 * Changed here: the service is the IOAccelerator of the Metal plug-in (DtvMetalAccelerator), opened
 * with the type DTV_HEVC_CONNECT_TYPE, where Apple's Sandbox lets a program open one; buffers are
 * made, mapped and given back through the selectors of dtv_hevc_uapi.h (MH_SEL_BUFFER, MH_SEL_FREE)
 * and not through the V3D user client's; MH_SEL_SYNC takes the bytes to clean.
 */
// The service on the IOAccelerator of the Metal plug-in. Every call is one selector
// or mapping on a connection that this decoder opened for itself.
// A program of Apple runs this inside its Sandbox: an open that is refused is no
// decoder, and nothing is said.
#include "kern.h"
#include <IOKit/IOKitLib.h>

bool mhk_connect(struct mhk *k) {
    k->conn = 0;
    io_service_t s = IOServiceGetMatchingService(0, IOServiceMatching("DtvMetalAccelerator"));
    if (!s) return false;
    io_connect_t c = 0;
    kern_return_t r = IOServiceOpen(s, mach_task_self(), DTV_HEVC_CONNECT_TYPE, &c);
    IOObjectRelease(s);
    if (r || !c) return false;
    k->conn = c;
    return true;
}
void mhk_disconnect(struct mhk *k) {
    if (k->conn) IOServiceClose(k->conn);
    k->conn = 0;
}
bool mhk_query(const struct mhk *k, struct mh_caps *caps) {
    *caps = (struct mh_caps){0};
    size_t n = sizeof *caps;
    return !IOConnectCallStructMethod(k->conn, MH_SEL_QUERY, 0, 0, caps, &n) && n == sizeof *caps &&
        caps->version == MH_VERSION && caps->available == 1;
}
bool mhk_create(const struct mhk *k, size_t bytes, struct mhk_buffer *b) {
    *b = (struct mhk_buffer){0};
    uint64_t in = bytes, out = 0;
    uint32_t n = 1;
    // The handle is what the mapping is asked for; it counts from 1.
    if (IOConnectCallScalarMethod(k->conn, MH_SEL_BUFFER, &in, 1, &out, &n) || n != 1 || !out || out > UINT32_MAX) return false;
    b->handle = (uint32_t)out;
    b->size = bytes;
    mach_vm_address_t at = 0;
    mach_vm_size_t size = 0;
    // The kernel chooses the address and the mapping is a cached one.
    if (IOConnectMapMemory64(k->conn, b->handle, mach_task_self(), &at, &size, kIOMapAnywhere) || !at || size < bytes) {
        b->map = (uint8_t *)at;
        mhk_destroy(k, b);
        return false;
    }
    b->map = (uint8_t *)at;
    b->mapped = size;
    return true;
}
void mhk_destroy(const struct mhk *k, struct mhk_buffer *b) {
    uint64_t h = b->handle;
    // MH_SEL_FREE does not remove the mapping, and it waits until no session uses it.
    if (b->map) IOConnectUnmapMemory64(k->conn, b->handle, mach_task_self(), (mach_vm_address_t)b->map);
    if (h) IOConnectCallScalarMethod(k->conn, MH_SEL_FREE, &h, 1, 0, 0);
    *b = (struct mhk_buffer){0};
}
bool mhk_sync(const struct mhk *k, const struct mhk_buffer *b, size_t bytes) {
    if (!b->handle || bytes > b->size) return false;
    uint64_t in[2] = {b->handle, bytes};
    return !IOConnectCallScalarMethod(k->conn, MH_SEL_SYNC, in, 2, 0, 0);
}
bool mhk_open(const struct mhk *k, const struct mh_open *open, uint32_t *session) {
    uint64_t out = 0;
    uint32_t n = 1;
    if (IOConnectCallMethod(k->conn, MH_SEL_OPEN, 0, 0, open, sizeof *open, &out, &n, 0, 0) || n != 1 || out > UINT32_MAX) return false;
    *session = (uint32_t)out;
    return true;
}
void mhk_close(const struct mhk *k, uint32_t session) {
    uint64_t in = session;
    IOConnectCallScalarMethod(k->conn, MH_SEL_CLOSE, &in, 1, 0, 0);
}
enum mhk_result mhk_submit(const struct mhk *k, const struct mh_job *job, uint64_t *serial) {
    uint32_t n = 1;
    kern_return_t r = IOConnectCallMethod(k->conn, MH_SEL_SUBMIT, 0, 0, job,
        sizeof *job + job->fifo_entries * sizeof(uint64_t), serial, &n, 0, 0);
    if (!r) return n == 1 ? MHK_OK : MHK_FAILED;
    return r == kIOReturnBusy || r == kIOReturnNoResources || r == kIOReturnNoSpace ? MHK_BUSY : MHK_FAILED;
}
enum mh_state mhk_wait(const struct mhk *k, uint32_t session, uint64_t serial, uint32_t timeout_us, uint32_t *took_us) {
    uint64_t in[3] = {session, serial, timeout_us}, out[2] = {0};
    uint32_t n = 2;
    kern_return_t r = IOConnectCallScalarMethod(k->conn, MH_SEL_WAIT, in, 3, out, &n);
    if (r == kIOReturnTimeout || r == kIOReturnAborted) return MH_PENDING;
    if (r || !n || out[0] > MH_DEAD) return MH_DEAD;
    if (took_us) *took_us = n > 1 ? (uint32_t)out[1] : 0;
    return (enum mh_state)out[0];
}
