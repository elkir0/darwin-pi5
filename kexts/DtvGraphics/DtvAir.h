/*
 * DtvAir.h: the CYW43455 as macOS's own Wi-Fi sees it (dtvwifi=2), for DtvWiFi.cpp, whose thread
 * owns the card.  The classes behind it, a controller and a station of Apple's IO80211Family, are
 * DtvAirKit.h's; see DtvAir.cpp.
 *
 * All of it is called from the core's thread alone, but for create and free.
 */
#ifndef DTV_AIR_H
#define DTV_AIR_H

#include <stdint.h>

struct DtvAir;
struct dtv_cyw43455;
struct dtv_cyw43455_heard;
struct dtv_cyw43455_link;

/* The memory, before the thread exists: a network may be heard before the start.  wake(ctx) ends
 * the thread's sleep, from any thread.  NULL: no memory. */
struct DtvAir *dtv_air_create(void (*wake)(void *ctx), void *ctx);

/* What dtv_air_create gave, or NULL.  Not once a start was tried, even one that failed: macOS may
 * still hold an object that points to it, and that wakes ctx. */
void dtv_air_free(struct DtvAir *air);

/* Once the firmware is up: reads the channels, then publishes the controller and the station.
 * False: a step failed and all of them were undone; the log says which one. */
bool dtv_air_start(struct DtvAir *air, struct dtv_cyw43455 *core);

/* After each dtv_cyw43455_service(): tells macOS what happened, carries out what it asked for,
 * and sends the frames that wait. */
void dtv_air_service(struct DtvAir *air, const struct dtv_cyw43455_link *link);

/* One frame that the card received. */
void dtv_air_receive(struct DtvAir *air, const uint8_t *frame, uint32_t len);

/* One network that a scan heard (dtv_cyw43455_ops.heard): copied, nothing else. */
void dtv_air_heard(struct DtvAir *air, const struct dtv_cyw43455_heard *heard);

/* The card stopped answering, and may be started again: macOS is told that the link is lost and
 * that the driver is no longer there, and what it had asked for ends.  link is the core's, which
 * knows. Then, once the card runs again, that the driver is back: macOS joins again by itself. */
void dtv_air_lost(struct DtvAir *air, const struct dtv_cyw43455_link *link);
void dtv_air_back(struct DtvAir *air);

/* The card is about to stop, or did: what waits is answered, and macOS told that the driver is no
 * longer there.  The interface stays, as macOS holds it. */
void dtv_air_stop(struct DtvAir *air);

#endif /* DTV_AIR_H */
