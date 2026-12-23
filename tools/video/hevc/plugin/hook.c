/*
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2, media/hevc/plugin/hook.c);
 * SPDX-License-Identifier: MIT
 *
 * Changed here: the log subsystem is tv.darwin.hevc, and DTV_HEVC=0 in the environment leaves
 * the plug-in out, without a rebuild.
 */
// Starts the HEVC decoder of ../src when the GPU plug-in is loaded into an app.
// It waits for VideoToolbox to appear and loads nothing by itself.
#include <os/log.h>
#include <stdlib.h>
#include <string.h>
#include "../src/provider.h"
static void hevcNote(const char *what, int value) {
    static os_log_t log;
    if (!log) log = os_log_create("tv.darwin.hevc", "decoder");
    os_log(log, "%{public}s %{public}s %d", getprogname(), what, value);
}
__attribute__((constructor)) static void hevcStart(void) {
    const char *p = getprogname();
    if (p && !strcmp(p, "WindowServer")) return;
    p = getenv("DTV_HEVC");    // 0: out, without a rebuild. The other switch is the kernel service.
    if (p && !strcmp(p, "0")) return;
    mhp_note = hevcNote;
    mhp_install();
}
