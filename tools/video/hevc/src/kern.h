/*
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2, media/hevc/src/kern.h);
 * SPDX-License-Identifier: MIT
 *
 * Changed here: mhk_sync takes the bytes to clean, and kern_dtv.c is the implementation.
 */
// Thin layer between the decoder and the kernel service of hevc_uapi.h.
// kern_dtv.c is the only implementation. On the Mac the tests put a stand-in
// kernel (tests/video/standin.c) below the IOKit calls it makes, so this
// layer is what gets tested too.
#ifndef MHK_H
#define MHK_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "hevc_uapi.h"
struct mhk { uint32_t conn; };              // one user client per decoder
struct mhk_buffer { uint32_t handle; uint8_t *map; size_t size, mapped; };
enum mhk_result { MHK_OK, MHK_BUSY, MHK_FAILED };  // after FAILED ask mhk_query whether the decoder is gone
bool mhk_connect(struct mhk *k);            // false: no accelerator or not allowed
void mhk_disconnect(struct mhk *k);
bool mhk_query(const struct mhk *k, struct mh_caps *caps);  // true only if a decode can be accepted
bool mhk_create(const struct mhk *k, size_t bytes, struct mhk_buffer *b);
void mhk_destroy(const struct mhk *k, struct mhk_buffer *b);
// Clean and invalidate the CPU cache over the first bytes of the buffer: a
// bitstream buffer is megabytes, a picture's data often a few KiB.
bool mhk_sync(const struct mhk *k, const struct mhk_buffer *b, size_t bytes);
bool mhk_open(const struct mhk *k, const struct mh_open *open, uint32_t *session);
void mhk_close(const struct mhk *k, uint32_t session);
// The FIFO entries follow the job in memory.
enum mhk_result mhk_submit(const struct mhk *k, const struct mh_job *job, uint64_t *serial);
enum mh_state mhk_wait(const struct mhk *k, uint32_t session, uint64_t serial, uint32_t timeout_us, uint32_t *took_us);
#endif
