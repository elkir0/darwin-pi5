/*
 * DtvScreen.h: the second screen (dtvscreen2=1|2): the driver of the HDMI port that does not show
 * the console, and its display as macOS sees it.  Private to the DtvScreen*.cpp.
 *
 * DtvScreen (DtvScreen.cpp) has the port, the buffers and one thread, which does all that touches
 * the hardware or takes time: the hot-plug line, the EDID, the signal, the frames' copies.
 * DtvScreenFramebuffer (DtvScreenFramebuffer.cpp, DtvScreenFrames.cpp) is the subclass of Apple's
 * IOMobileFramebufferLegacy: what macOS calls, on its threads and on its family's work loop.
 *
 * Two locks, neither the first display's: fLock, for the few words of what comes next
 * (dtv_screen.h), never held while something else is waited for; and the gate of this display's own
 * work loop, which init() of Apple's class makes, for the swaps, the frames on their way and the
 * cursor.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef DTV_SCREEN_SHELL_H
#define DTV_SCREEN_SHELL_H

#include "DtvIOSurface.h"
#include "DtvScreenApple.h"
#include "dtv_edid.h"
#include "dtv_fbring.h"
#include "dtv_kms.h"
#include "dtv_modes.h"
#include "dtv_screen.h"
#include "dtv_timings.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>

class DtvScreenFramebuffer;

/* What the core's register calls are given: the port, and whether its lines are for the log. */
struct DtvScreenRegs {
	uint32_t port;
	bool quiet;
};

/* One line of the log, "dtv screen2: " before it. */
void dtvScreenLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Microseconds since the boot. */
uint64_t dtvScreenMicros(void);
/* Lines that may come often: the first 8, then one by power of ten. */
bool dtvScreenLogDue(uint32_t *count);

class DtvScreen : public IOService
{
	OSDeclareDefaultStructors(DtvScreen);

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	/* From the framebuffer, on any thread. */
	void wake(void);	  /* there is something to do */
	IOReturn ask(uint32_t id); /* the signal of that timing ID: waits for it */
	void power(bool on);
	void endSignal(void); /* the machine stops: dark, in two seconds at most */

	/* From the framebuffer, on the screen's thread, where the starts and the stops are too: no
	 * buffer is ever armed across one. */
	bool lit(void) const { return fKms.on; }
	const struct dtv_timing &signal(void) const { return fSignal; }
	uint32_t scanWidth(void) const { return fScanW; }
	uint32_t scanHeight(void) const { return fScanH; }
	uint32_t pitch(void) const { return fPitch; }
	uint8_t *buffer(uint32_t i) const { return fBytes[i]; }
	bool byGpu(void) const { return fGpu; }
	void gpuGivenUp(void) { fGpu = false; }
	int freeBuffer(void) const;
	bool arm(uint32_t i);
	bool dark(void); /* false: the buffers may still be read, and are nobody's any more */
	enum dtv_screen_lit scan(uint32_t width, uint32_t height); /* the signal again, buffer 0 */
	void lost(const char *why);
	bool keeps(void); /* a frame that comes now is for the signal on its way */
	void black(uint32_t i, uint32_t width, uint32_t height);

      private:
	IOLock *fLock;
	bool fWake;    /* fLock: the thread is to look again */
	bool fRunning; /* fLock: the thread answers */
	bool fQuit;    /* fLock */
	uint32_t fArg;
	struct dtv_screen fState;
	DtvScreenFramebuffer *fFramebuffer;

	struct DtvScreenRegs fRegs;
	struct dtv_kms fKms;
	bool fReported; /* the registers around the first start, for the log */

	IOBufferMemoryDescriptor *fMemory[DTV_KMS_BUFFERS];
	IOMemoryMap *fMap[DTV_KMS_BUFFERS];
	uint8_t *fBytes[DTV_KMS_BUFFERS];
	uint64_t fPhys[DTV_KMS_BUFFERS];
	uint32_t fPitch, fWidest, fTallest;
	bool fGpu;

	uint8_t fEdid[DTV_EDID_MAX_BLOCKS * DTV_EDID_BLOCK_BYTES];
	struct dtv_edid_info fInfo;
	bool fHasInfo;
	struct dtv_timings fAll, fOffer;
	struct dtv_timing fSignal;
	uint32_t fScanW, fScanH;

	static void threadEntry(void *self, wait_result_t);
	void work(void);
	const char *bringUp(void);
	const char *takePort(void);
	bool makeBuffers(uint32_t width, uint32_t height);
	void dropBuffers(void);
	const char *findBuffers(void);
	void giveToGpu(void);
	bool publish(void);

	bool step(void); /* one step of dtv_screen.h; false when there is none */
	void readMonitor(void);
	void light(uint32_t id);
	void tell(uint32_t id);
	void gone(void);
	enum dtv_screen_lit startSignal(const struct dtv_timing *timing, uint32_t width,
					uint32_t height);
};

/* A frame of WindowServer's on its way to a buffer. */
struct DtvScreenFrame {
	IOSurface *surface;	  /* retained and prepared until its copy is over */
	IOMemoryDescriptor *desc; /* its memory, retained */
	uint64_t offset;
	uint32_t format, stride, width, height;
	struct {
		int32_t x, y;
		uint32_t w, h;
	} rect; /* where macOS puts it on the display */
	uint64_t givenAt;
};

class DtvScreenFramebuffer : public IOMobileFramebufferLegacy
{
	OSDeclareDefaultStructors(DtvScreenFramebuffer);

      public:
	/* Made and started under the screen, or NULL.  Apple's start() registers the service. */
	static DtvScreenFramebuffer *make(DtvScreen *screen, const struct dtv_timings *offer);

	/* The screen's thread. */
	void announce(const struct dtv_timings *offer, const struct dtv_edid_info *info,
		      const struct dtv_timing *now);
	void modeIs(const struct dtv_timing *now); /* the size and the ID that macOS reads */
	void tellPresence(bool present);
	void rest(bool forget); /* no buffer is shown: the cursor has nothing to be drawn on */
	void paceIs(uint32_t us) { fPeriodUs = us; }
	bool showNext(void); /* one frame; false when there is none */
	void sayCost(void);

	/* The ten slots of the IOService range that Apple's class overrides. */
	void free() APPLE_KEXT_OVERRIDE;
	bool init(OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	void systemWillShutdown(IOOptionBits specifier) APPLE_KEXT_OVERRIDE;
	IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOWorkLoop *getWorkLoop() const APPLE_KEXT_OVERRIDE;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
			       IOUserClient **handler) APPLE_KEXT_OVERRIDE;
	IOReturn setPowerState(unsigned long powerStateOrdinal,
			       IOService *whatDevice) APPLE_KEXT_OVERRIDE;

/* Apple's own slots: seven integers and one back, whatever the method (tools/kexthdr). */
#define DTV_SCREEN_ARGS                                                                            \
	uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7
#define DTV_SCREEN_SLOT(N) uint64_t __kexthdr_slot_##N(DTV_SCREEN_ARGS) APPLE_KEXT_OVERRIDE;
#define DTV_SCREEN_PURE(N) uint64_t __kexthdr_pure_##N(DTV_SCREEN_ARGS) APPLE_KEXT_OVERRIDE;
/* A slot whose whole body is its answer. */
#define DTV_SCREEN_ANSWER(N, RET)                                                                  \
	uint64_t __kexthdr_slot_##N(DTV_SCREEN_ARGS) APPLE_KEXT_OVERRIDE                           \
	{                                                                                          \
		(void)a1, (void)a2, (void)a3, (void)a4, (void)a5, (void)a6, (void)a7;              \
		return (RET);                                                                      \
	}

	DTV_SCREEN_SLOT(272) /* has_multiple_dcp */
	DTV_SCREEN_SLOT(291) /* set_digital_out_mode */
	DTV_SCREEN_SLOT(294) /* get_dot_pitch */
	DTV_SCREEN_SLOT(315) /* add_notification */
	DTV_SCREEN_SLOT(365) /* get_display_size */
	DTV_SCREEN_SLOT(409) /* start_hardware */
	DTV_SCREEN_SLOT(410) /* stop_hardware_gated */
	DTV_SCREEN_SLOT(411) /* swap_begin_gated */
	DTV_SCREEN_SLOT(419) /* do_power_state_change_gated */
	DTV_SCREEN_PURE(318_set_notify_tag_mask_gated)
	DTV_SCREEN_PURE(320_supported_frame_info)
	DTV_SCREEN_PURE(361_factory_portal)
	DTV_SCREEN_PURE(362_executeFactoryConfigurations_gated)
	DTV_SCREEN_PURE(428_set_frame_info_notification_state_gated)
	DTV_SCREEN_PURE(429_do_swap_info_notify_gated)
	DTV_SCREEN_PURE(462_notify_swap_done_gated)
	DTV_SCREEN_PURE(463_notify_crc_ready_gated)
	DTV_SCREEN_PURE(470_are_timings_enabled)

/* The slots that DtvMobileFramebuffer answers with a value, most of them local to Apple's kext,
 * with the same answers: AppleParavirtDisplay's.  Its table has their names and the reasons. */
#define DTV_SCREEN_THIS ((uint64_t)(uintptr_t)this)
#define DTV_SCREEN_UNSUPPORTED ((uint64_t)0xe00002c7)
	DTV_SCREEN_ANSWER(273, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(274, 1)
	DTV_SCREEN_ANSWER(288, 0)
	DTV_SCREEN_ANSWER(319, 0)
	DTV_SCREEN_ANSWER(326, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(327, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(332, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(333, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(334, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(335, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(336, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(337, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(338, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(339, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(340, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(341, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(342, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(343, 0) /* swap_set_color_matrix: taken, or WindowServer asks for ever */
	DTV_SCREEN_ANSWER(357, dtv_screen_absolute_time())
	DTV_SCREEN_ANSWER(358, 0)
	DTV_SCREEN_ANSWER(363, fModeW) /* display_width */
	DTV_SCREEN_ANSWER(364, fModeH) /* display_height */
	DTV_SCREEN_ANSWER(366, 0x80000000)
	DTV_SCREEN_ANSWER(367, 7)
	DTV_SCREEN_ANSWER(368, 1)
	/* global_index: IOMobileFramebufferUserClient gives it to programs as the framebuffer's
	 * ID (s_get_framebuffer_id, 0xfffffe00094ccbe0), so it must not be the first display's,
	 * 0x11 as in Apple's inline.  Pectin gives each display an ID of its own too. */
	DTV_SCREEN_ANSWER(369, 0x12)
	DTV_SCREEN_ANSWER(370, 0)
	DTV_SCREEN_ANSWER(371, 0)
	DTV_SCREEN_ANSWER(372, 0)
	DTV_SCREEN_ANSWER(373, 0)
	DTV_SCREEN_ANSWER(374, 0)
	DTV_SCREEN_ANSWER(375, 0)
	DTV_SCREEN_ANSWER(376, 0)
	DTV_SCREEN_ANSWER(377, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(378, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(379, 0)
	DTV_SCREEN_ANSWER(380, DTV_SCREEN_THIS + 0x1498)
	DTV_SCREEN_ANSWER(381, 0)
	DTV_SCREEN_ANSWER(385, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(386, 0)
	DTV_SCREEN_ANSWER(387, 1)
	DTV_SCREEN_ANSWER(388, 0)
	DTV_SCREEN_ANSWER(389, 0)
	DTV_SCREEN_ANSWER(390, 0)
	DTV_SCREEN_ANSWER(391, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(392, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(393, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(394, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(395, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(396, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(397, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(398, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(399, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(400, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(401, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(402, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(403, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(404, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(405, (absolutetime_to_nanoseconds(a1, (uint64_t *)a2), (uint64_t)0))
	DTV_SCREEN_ANSWER(406, (nanoseconds_to_absolutetime(a1, (uint64_t *)a2), (uint64_t)0))
	DTV_SCREEN_ANSWER(407, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(415, __kexthdr_slot_411(0, 0, 0, 0, 0, 0, 0))
	DTV_SCREEN_ANSWER(417, 1) /* verify_swap: every one */
	DTV_SCREEN_ANSWER(424, 0)
	DTV_SCREEN_ANSWER(426, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(430, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(441, 0)
	DTV_SCREEN_ANSWER(442, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(443, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(445, 0)
	DTV_SCREEN_ANSWER(446, 0)
	DTV_SCREEN_ANSWER(448, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(449, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(450, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(451, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(452, 0)
	DTV_SCREEN_ANSWER(453, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(454, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(455, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(456, DTV_SCREEN_UNSUPPORTED)
	DTV_SCREEN_ANSWER(457, 1)
	DTV_SCREEN_ANSWER(461, 1)
	DTV_SCREEN_ANSWER(466, 0)
	DTV_SCREEN_ANSWER(467, 1)
	DTV_SCREEN_ANSWER(472, 0)
	DTV_SCREEN_ANSWER(473, 0)
	DTV_SCREEN_ANSWER(474, 0)
	DTV_SCREEN_ANSWER(475, 0)
	DTV_SCREEN_ANSWER(476, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(477, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(478, DTV_SCREEN_THIS)
	DTV_SCREEN_ANSWER(480, DTV_SCREEN_THIS)

      private:
	enum { kCursorMax = 256 }; /* the largest cursor image kept, in pixels a side */

	/* What the thread keeps of a frame from one hold of the gate to the next. */
	struct Step {
		DtvScreenFrame frame;
		struct dtv_screen_picture picture;
		int buffer;
		bool wanted; /* not given for a signal that is gone */
		bool copied;
		bool again; /* the signal is to be lit again, for another picture size */
	};

	DtvScreen *fScreen;
	uint32_t fModeW, fModeH, fDotPitch;
	bool fPresent, fWasPresent; /* what macOS was told */
	bool fOff;		    /* what the last power notification said */
	OSArray *fColours, *fTimings; /* the IOAV elements announced, kept as Apple's does */

	/* The swaps (gate). */
	IOTimerEventSource *fRetire;
	uint32_t fPeriodUs, fDepth;
	uint8_t *fPresented;
	uint64_t fRetiredAt;
	struct dtv_fbring fRing;
	DtvScreenFrame fFrame[DTV_FBRING_FRAMES];
	int fFront; /* the buffer shown or armed last, -1: none */

	/* The cursor (gate). */
	uint32_t *fCursor, *fCursorSave;
	uint32_t fCursorW, fCursorH;
	int32_t fCursorX, fCursorY; /* on the display, as macOS gives it */
	bool fCursorVisible, fCursorKnown, fCursorSaved;
	const IOSurface *fCursorSurface; /* only compared */
	uint32_t fCursorID, fCursorLock, fCursorUnlock;
	struct {
		uint32_t x, y, w, h;
	} fSaved;
	struct {
		int32_t x, y;
		uint32_t w, h;
	} fShownRect;		  /* the rectangle of the frame shown */
	uint32_t fShownW, fShownH; /* and its size in the buffer */

	/* The screen's thread. */
	struct {
		uint32_t w, h;
	} fHeld[DTV_KMS_BUFFERS]; /* what the last frame filled of each buffer, 0: not known */
	uint32_t fRefusedW, fRefusedH;
	uint32_t fShown, fGpuFailures, fLateLog, fGpuLog, fKindLog;
	uint32_t fCostEvery; /* dtvfbcost: seconds, 0: off */
	struct {
		uint64_t since;
		uint32_t shown, gpu, replaced, dropped, waits;
		uint64_t age, copy, clean, lock;
	} fCost;

	static void retireAction(OSObject *owner, IOTimerEventSource *sender);
	static IOReturn restGated(OSObject *owner, void *forget, void *, void *, void *);
	static IOReturn takeGated(OSObject *owner, void *step, void *, void *, void *);
	static IOReturn showGated(OSObject *owner, void *step, void *, void *, void *);
	void swapBegin(void);
	void retire(void);
	bool cleanQueue(void);
	uint8_t *takeHead(void);
	void complete(void);
	void armRetire(uint64_t takenAt);
	void give(const uint8_t *req, IOSurface *surface);
	static void letGo(DtvScreenFrame *frame);
	bool draw(Step *step);
	bool copyFrame(const Step *step);
	bool copyByProcessor(const Step *step);
	bool cursorNote(const uint8_t *req, uint32_t layers);
	bool cursorRead(IOSurface *surface);
	void cursorErase(void);
	void cursorDraw(void);
	void announceAttributes(const struct dtv_timings *offer, const struct dtv_edid_info *info);
	bool announceTimings(const struct dtv_timings *offer);
	void announceLimits(const struct dtv_timings *offer);
};

#endif /* DTV_SCREEN_SHELL_H */
