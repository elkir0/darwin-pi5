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

/* With a queue (DTV_FAKE_QUEUE): the jobs queued so far, */
unsigned rwa_dryrun_jobs(void);

/* the waits for one that reached the kernel (not the polls), */
unsigned rwa_dryrun_waits(void);

/* and the n-th job from now on fails: its first waiter is told. */
void rwa_dryrun_fail(unsigned n);

/* Whether the jobs queued from now on only read the BO mapped at `map`, so that the processor
 * may read it meanwhile. Until this says so, a job is taken to write all its BOs. */
void rwa_dryrun_only_read(const void *map, int only_read);

/*
 * An IOSurface the kernel imports from now on: its ID, its memory and how to read its seed. A job
 * that names it fills it with `fill`, as a GPU that copies an image into it. The caches are kept
 * account of as DtvV3D does (dtv_v3d_import_*, dtv_v3d_hw.c): after rwa_dryrun_surface_wrote(),
 * the processor's lines are dirty until a job that the kernel cleans them for, and a job it does
 * not clean them for is a fault, since they could land on what the GPU wrote. With no memory the
 * surface is imported no more (IDs are used again), and with the same memory only `fill` changes.
 */
void rwa_dryrun_surface(unsigned id, void *memory, unsigned long long size,
			unsigned (*seed)(unsigned id), unsigned char fill);
void rwa_dryrun_surface_wrote(unsigned id);

/* The surfaces imported and not freed, the calls that imported one, and the jobs that named one. */
unsigned rwa_dryrun_surfaces_held(void);
unsigned rwa_dryrun_imports(void);
unsigned rwa_dryrun_surface_jobs(void);

/*
 * With DTV_FAKE_DAMAGE=1 the kernel knows the extension that says what a job writes in the
 * surfaces it names (dtv_v3d_abi.h: struct dtv_v3d_damage_ext), as DtvV3D does with dtvfbdamage;
 * without it, a job that has one is refused. What the jobs wrote in a surface since the last call:
 * 0 nothing, 1 the rectangle left in rect (x0, y0, x1, y1; x in bytes of a row, all that was
 * claimed together), 2 anywhere. And the last seed that the driver said is its own move, 0 before
 * the first.
 */
int rwa_dryrun_surface_written(unsigned id, unsigned rect[4]);
unsigned rwa_dryrun_surface_seed(unsigned id);

#endif /* DTV_FAKE_KERNEL_H */
