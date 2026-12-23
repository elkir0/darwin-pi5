/*
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2, media/hevc/src/provider.h);
 * SPDX-License-Identifier: MIT
 *
 * Changed here: nothing but this comment.
 */
// VideoToolbox side: one decoder class for hvc1 and hev1, registered when
// VideoToolbox appears in the process. Never loads VideoToolbox itself.
#ifndef MH_PROVIDER_H
#define MH_PROVIDER_H
void mhp_install(void);
extern void (*mhp_note)(const char *what, int value);   // optional log
#endif
