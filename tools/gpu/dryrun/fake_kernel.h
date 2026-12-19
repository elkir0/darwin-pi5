/*
 * fake_kernel.h: what the fake kernel of the V3D dry run (fake_kernel.c) tells
 * the program that draws (draw.c).
 *
 * The fake kernel is linked into libdtv-air.dylib, under Mesa, and that library
 * exports the symbols named rwa_* and no other: hence the names.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_FAKE_KERNEL_H
#define DTV_FAKE_KERNEL_H

/* The jobs with a binning list, that is with a draw in them, submitted so far. */
unsigned rwa_dryrun_draw_jobs(void);

/* The submissions refused so far, each with a line on stderr. */
unsigned rwa_dryrun_faults(void);

#endif /* DTV_FAKE_KERNEL_H */
