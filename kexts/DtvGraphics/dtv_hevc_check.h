/*
 * dtv_hevc_check.h:
 * the contract of dtv_hevc_check.c: what hfe_check_fifo proves of a command FIFO that came
 * from a program, and what it does not.
 *
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2,
 * drivers/video/check.h).  Only the include names changed: the code and its style are Pectin's,
 * and so are the rules it encodes, which Pectin's tests established on the same chip.
 *
 * SPDX-License-Identifier: MIT
 */
// Kernel side check of a command FIFO that came from user space. It shares no
// code with the parser and trusts nothing but its own copies of the arguments.
#ifndef HEVCFE_CHECK_H
#define HEVCFE_CHECK_H
#include "dtv_hevcfe.h"
// fifo must already be a private copy or mapped read-only for the client:
// checking shared memory proves nothing.
// On success every bitstream read lies inside b->bitstream, every register is
// a known one in the known order, all coordinates lie inside the
// picture, progress is strictly forward and the last command waits for the
// last CTB. It does not prove that the bitstream itself is decodable.
bool hfe_check_fifo(const struct hfe_picture *p, const struct hfe_buffers *b, const uint64_t *fifo);
#endif
