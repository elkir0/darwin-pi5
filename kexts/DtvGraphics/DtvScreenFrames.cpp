/*
 * DtvScreenFrames: how a frame of WindowServer's reaches the second screen, and the cursor.  The rest
 * of the class is in DtvScreenFramebuffer.cpp.
 *
 * WindowServer's swaps come on the family's work loop, one at a time.  A frame is given to the
 * screen's thread, which copies it into a buffer that the HVS neither scans nor has armed, by the
 * GPU's TFU if the kernel takes it, draws the cursor on it, and arms the buffer: the HVS takes it at
 * its next frame.  The swap completes a period of the signal after it was taken, or after the end
 * of the frame before, whichever is first, and never while the frame before is still copied:
 * dtv_fbring.h says why that is right.  A swap of the cursor alone completes at once.  All of it
 * is what the first display does with dtvfbring=2 dtvfbcursor=1 dtvfbpace=1 (DtvMobileFramebuffer.cpp).
 *
 * Each frame is copied whole.  The kernel's dtv_v3d_take_damage() forgets what it tells: were a
 * surface on both displays, as when one mirrors the other, one's question would take the answer from
 * the other, and the first display would show an old piece.
 *
 * SPDX-License-Identifier: MIT
 */
#include "DtvScreen.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <string.h>

enum {
	kWaitBufferMs = 200, /* for a buffer to come free: several frames of any signal */
	kWaitDrawnMs = 1000, /* for the GPU to end what it draws in a frame */
	kGpuGiveUp = 8,	     /* the GPU's copies that fail in a row */
	kLineStartUs = 500,
	kFormatBGRA = 0x42475241,
	kFormatL10R = 0x6c313072, /* 'l10r': 10 bits a colour */
};

static uint64_t micros(uint64_t ticks)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(ticks, &ns);
	return ns / 1000;
}

/* --- The swap queue (the gate held) ----------------------------------------------------------- */

/* The family's four drops, as AppleParavirtDisplay's clean_queue_gated().  False: nothing to take. */
bool DtvScreenFramebuffer::cleanQueue(void)
{
	if (*(void **)((uint8_t *)this + kFB_QueueFirst) == nullptr) {
		return false;
	}
	if (IOMobileFramebufferLegacy::__kexthdr_slot_433(0, 0, 0, 0, 0, 0, 0) != 0) {
		return false;
	}
	IOMobileFramebufferLegacy::__kexthdr_slot_435(0, 0, 0, 0, 0, 0, 0);
	IOMobileFramebufferLegacy::__kexthdr_slot_431(0, 0, 0, 0, 0, 0, 0);
	IOMobileFramebufferLegacy::__kexthdr_slot_436(0, 0, 0, 0, 0, 0, 0);
	return true;
}

/* The head of the queue becomes the current swap, or NULL. */
uint8_t *DtvScreenFramebuffer::takeHead(void)
{
	uint8_t *bytes = (uint8_t *)this;
	uint8_t *req = *(uint8_t **)(bytes + kFB_QueueFirst);

	if (req == nullptr) {
		return nullptr;
	}
	*(void **)(bytes + kFB_CurrentSwap) = req;
	dtv_screen_swap_state(this, (IOMFBSwapIORequest *)req, 2);
	/* TAILQ_REMOVE */
	uint8_t *next = *(uint8_t **)(req + kSwap_TqeNext);
	uint8_t **prev = *(uint8_t ***)(req + kSwap_TqePrev);
	if (next != nullptr) {
		*(uint8_t ***)(next + kSwap_TqePrev) = prev;
	} else {
		*(uint8_t ***)(bytes + kFB_QueueLast) = prev;
	}
	if (prev != nullptr) {
		*prev = next;
	}
	*(uint8_t **)(req + kSwap_TqeNext) = nullptr;
	*(uint8_t ***)(req + kSwap_TqePrev) = nullptr;
	return req;
}

/* swap_complete_gated(): tells, releases, and frees the place of the current swap. */
void DtvScreenFramebuffer::complete(void)
{
	const uint8_t *cur = *(uint8_t *const *)((const uint8_t *)this + kFB_CurrentSwap);
	bool frame = cur != nullptr && cur == fPresented;

	fPresented = nullptr;
	IOMobileFramebufferLegacy::__kexthdr_slot_416(0, 0, 0, 0, 0, 0, 0);
	if (frame) {
		fRetiredAt = mach_absolute_time();
	}
}

void DtvScreenFramebuffer::armRetire(uint64_t takenAt)
{
	uint64_t spent;

	if (fRetiredAt != 0 && fRetiredAt < takenAt) {
		takenAt = fRetiredAt;
	}
	spent = micros(mach_absolute_time() - takenAt);
	fRetire->setTimeoutUS(spent + kLineStartUs < fPeriodUs ? (UInt32)(fPeriodUs - spent)
							       : (UInt32)kLineStartUs);
}

void DtvScreenFramebuffer::retireAction(OSObject *owner, IOTimerEventSource *)
{
	static_cast<DtvScreenFramebuffer *>(owner)->retire();
}

void DtvScreenFramebuffer::retire(void)
{
	if (*(void **)((uint8_t *)this + kFB_CurrentSwap) != nullptr) {
		if (!dtv_fbring_may_complete(&fRing)) {
			fRetire->setTimeoutUS(kLineStartUs);
			return;
		}
		complete();
	}
	swapBegin();
}

uint64_t DtvScreenFramebuffer::__kexthdr_slot_411(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
						  uint64_t, uint64_t)
{
	swapBegin(); /* swap_begin_gated() */
	return 0;
}

/* Takes swaps while the slot is free: one with a frame keeps it until its tick, the others complete at
 * once.  A swap behind a frame that carries the cursor alone does not wait for that tick. */
void DtvScreenFramebuffer::swapBegin(void)
{
	uint8_t *bytes = (uint8_t *)this;

	if (fDepth != 0 || fRetire == nullptr) {
		return; /* called again from complete(): the loop below goes on */
	}
	fDepth++;
	for (uint32_t round = 0; round < 32; round++) {
		uint8_t *cur = *(uint8_t **)(bytes + kFB_CurrentSwap);
		uint8_t *head = *(uint8_t **)(bytes + kFB_QueueFirst);

		if (cur != nullptr && cur == fPresented && head != nullptr &&
		    (*(uint32_t *)(head + kSwap_LayerMask) & 1) == 0 &&
		    dtv_fbring_may_complete(&fRing)) {
			complete();
			continue;
		}
		if (cur != nullptr || !cleanQueue()) {
			break;
		}
		uint64_t takenAt = mach_absolute_time();
		uint8_t *req = takeHead();
		if (req == nullptr) {
			break;
		}
		if ((*(uint32_t *)(req + kSwap_Intent) | 8) != 8) {
			/* dropSwap_gated(req, false) */
			IOMobileFramebufferLegacy::__kexthdr_slot_434((uint64_t)req, 0, 0, 0, 0, 0, 0);
			continue;
		}
		uint32_t layers = *(uint32_t *)(req + kSwap_LayerMask);
		IOSurface *surface = *(IOSurface **)(req + kSwap_Surface0);
		if (cursorNote(req, layers)) {
			cursorErase();
			cursorDraw();
		}
		if ((layers & 1) != 0 && surface != nullptr) {
			give(req, surface);
			fPresented = req;
			armRetire(takenAt);
			break;
		}
		complete();
	}
	if (*(void **)(bytes + kFB_CurrentSwap) == nullptr &&
	    *(void **)(bytes + kFB_QueueFirst) != nullptr) {
		fRetire->setTimeoutUS(fPeriodUs);
	}
	fDepth--;
}

/* --- A frame on its way -------------------------------------------------------------------------- */

void DtvScreenFramebuffer::letGo(DtvScreenFrame *frame)
{
	frame->desc->release();
	frame->surface->complete();
	frame->surface->release();
	frame->surface = nullptr;
}

/* Layer 0 for the thread (the gate held).  One it cannot read is left out: its swap completes. */
void DtvScreenFramebuffer::give(const uint8_t *req, IOSurface *surface)
{
	DtvScreenFrame frame = {};
	bool replaced = false, wake = false;
	const uint64_t width = surface->getWidth(), height = surface->getHeight();
	const uint64_t stride = surface->getBytesPerRow();

	frame.format = surface->getPixelFormat();
	if (surface->isTiled() || surface->getPlaneCount() > 1 ||
	    (frame.format != kFormatBGRA && frame.format != kFormatL10R)) {
		if (dtvScreenLogDue(&fKindLog)) {
			dtvScreenLog("a frame of format %#x%s is not shown (%u in all)", frame.format,
				     surface->isTiled() ? ", tiled," : "", fKindLog);
		}
		return;
	}
	surface->prepare();
	frame.surface = surface;
	frame.desc = surface->getMemoryDescriptor();
	frame.offset = surface->getBaseOffset();
	if (frame.desc == nullptr || width == 0 || height == 0 || width > 16384 || height > 16384 ||
	    stride < width * 4 || stride > 0x40000 ||
	    frame.offset + (height - 1) * stride + width * 4 > (uint64_t)frame.desc->getLength()) {
		surface->complete();
		return;
	}
	frame.stride = (uint32_t)stride;
	frame.width = (uint32_t)width;
	frame.height = (uint32_t)height;
	memcpy(&frame.rect, req + kSwap_Layer0Dest, sizeof(frame.rect));
	frame.givenAt = mach_absolute_time();
	surface->retain();
	frame.desc->retain();

	uint32_t place = dtv_fbring_put(&fRing, &replaced, &wake);
	if (replaced) {
		letGo(&fFrame[place]);
		fCost.replaced++;
	}
	fFrame[place] = frame;
	if (wake) {
		fScreen->wake();
	}
}

IOReturn DtvScreenFramebuffer::takeGated(OSObject *owner, void *arg, void *, void *, void *)
{
	DtvScreenFramebuffer *self = static_cast<DtvScreenFramebuffer *>(owner);
	Step *step = static_cast<Step *>(arg);
	uint32_t place = 0;

	if (!dtv_fbring_take(&self->fRing, &place)) {
		return kIOReturnNotReady;
	}
	step->frame = self->fFrame[place];
	step->wanted = self->fRing.given[place] == self->fRing.epoch;
	return kIOReturnSuccess;
}

/* The copy is over: the frame's surface is let go, and the buffer shown with the cursor where it is
 * now.  When the signal is to be lit again, dtv_kms_start shows it. */
IOReturn DtvScreenFramebuffer::showGated(OSObject *owner, void *arg, void *, void *, void *)
{
	DtvScreenFramebuffer *self = static_cast<DtvScreenFramebuffer *>(owner);
	Step *step = static_cast<Step *>(arg);
	bool wanted = dtv_fbring_done(&self->fRing);

	letGo(&step->frame);
	if (!step->copied || !wanted) {
		self->fCost.dropped++;
		return kIOReturnAborted;
	}
	self->fFront = step->buffer;
	self->fCursorSaved = false;
	self->fShownRect.x = step->frame.rect.x;
	self->fShownRect.y = step->frame.rect.y;
	self->fShownRect.w = step->frame.rect.w;
	self->fShownRect.h = step->frame.rect.h;
	self->fShownW = step->picture.copy_w;
	self->fShownH = step->picture.copy_h;
	self->cursorDraw();
	__asm__ volatile("dsb sy" ::: "memory"); /* every pixel, before the HVS may read */
	if (!step->again && !self->fScreen->arm((uint32_t)step->buffer)) {
		self->fFront = -1;
		return kIOReturnIOError;
	}
	self->fCost.age += mach_absolute_time() - step->frame.givenAt;
	self->fCost.shown++;
	self->fShown++;
	return kIOReturnSuccess;
}

/* No buffer is shown any more, or not as it was.  forget: the frames on their way were drawn for
 * something else. */
IOReturn DtvScreenFramebuffer::restGated(OSObject *owner, void *forget, void *, void *, void *)
{
	DtvScreenFramebuffer *self = static_cast<DtvScreenFramebuffer *>(owner);

	self->fFront = -1;
	self->fCursorSaved = false;
	if (forget != nullptr) {
		dtv_fbring_forget(&self->fRing);
	}
	return kIOReturnSuccess;
}

void DtvScreenFramebuffer::rest(bool forget)
{
	getWorkLoop()->runAction(&DtvScreenFramebuffer::restGated, this, forget ? this : nullptr);
}

/* --- The screen's thread --------------------------------------------------------------------------- */

bool DtvScreenFramebuffer::showNext(void)
{
	IOWorkLoop *loop = getWorkLoop();
	Step step = {};
	IOReturn shown;

	if (loop->runAction(&DtvScreenFramebuffer::takeGated, this, &step) != kIOReturnSuccess) {
		return false;
	}
	if (!fScreen->lit() && fScreen->keeps()) {
		return false; /* it stays where it is: the signal comes first, then it */
	}
	step.copied = step.wanted && fScreen->lit() && draw(&step);
	shown = loop->runAction(&DtvScreenFramebuffer::showGated, this, &step);
	if (shown == kIOReturnIOError) {
		fScreen->lost("a buffer could not be armed");
	} else if (step.again && shown != kIOReturnSuccess) {
		/* The port is dark, and this frame was put aside meanwhile. */
		fScreen->lost("its picture went away");
	} else if (step.again) {
		const struct dtv_timing &signal = fScreen->signal();
		enum dtv_screen_lit how;

		dtvScreenLog("macOS draws %ux%u on a signal of %ux%u: lit again for it",
			     step.picture.scan_w, step.picture.scan_h, signal.width, signal.height);
		how = fScreen->scan(step.picture.scan_w, step.picture.scan_h);
		if (how == DTV_SCREEN_REFUSED || how == DTV_SCREEN_FAILED) {
			/* Unscaled then: small, at the top left, but there. */
			fRefusedW = step.picture.scan_w;
			fRefusedH = step.picture.scan_h;
			how = fScreen->scan(signal.width, signal.height);
		}
		if (how != DTV_SCREEN_LIT) {
			rest(false);
		}
		if (how != DTV_SCREEN_LIT && how != DTV_SCREEN_NEVER) {
			fScreen->lost("not lit again");
		}
	}
	if (fShown == 1 && shown == kIOReturnSuccess) {
		fShown++;
		dtvScreenLog("the first frame is shown: %ux%u, copied by the %s", step.picture.copy_w,
			     step.picture.copy_h, fScreen->byGpu() ? "GPU" : "processor");
	}
	return true;
}

/* The frame in a buffer.  A picture of another size than the one scanned needs the signal lit again:
 * dtv_kms.h has no other way.  The port goes dark first, for buffer 0 to be free to fill. */
bool DtvScreenFramebuffer::draw(Step *step)
{
	const struct dtv_timing &signal = fScreen->signal();
	DtvScreenFrame *frame = &step->frame;
	struct dtv_screen_picture *p = &step->picture;

	if (!dtv_screen_fit(p, frame->width, frame->height, frame->rect.w, frame->rect.h, signal.width,
			    signal.height)) {
		return false;
	}
	if (p->scan_w == fRefusedW && p->scan_h == fRefusedH) {
		p->scan_w = signal.width;
		p->scan_h = signal.height;
	}
	step->again = p->scan_w != fScreen->scanWidth() || p->scan_h != fScreen->scanHeight();
	/* What the GPU still draws in it. */
	if (dtv_v3d_wait_surface(frame->desc, kWaitDrawnMs) != 0 && dtvScreenLogDue(&fLateLog)) {
		dtvScreenLog("a frame was not drawn in %u ms, shown as it is (%u in all)",
			     (uint32_t)kWaitDrawnMs, fLateLog);
	}
	if (step->again) {
		rest(false);
		if (!fScreen->dark()) {
			step->again = false; /* the port is given up */
			return false;
		}
		step->buffer = 0;
		fScreen->black(0, signal.width, signal.height);
		fHeld[0].w = p->copy_w;
		fHeld[0].h = p->copy_h;
	} else {
		uint32_t waited = 0;

		while ((step->buffer = fScreen->freeBuffer()) < 0 && waited < kWaitBufferMs) {
			waited++; /* the HVS takes the one armed at its next frame */
			IOSleep(1);
		}
		fCost.waits += waited;
		if (step->buffer < 0) {
			fScreen->lost("no buffer came free");
			return false;
		}
	}
	return copyFrame(step);
}

bool DtvScreenFramebuffer::copyFrame(const Step *step)
{
	const DtvScreenFrame *frame = &step->frame;
	const struct dtv_screen_picture *p = &step->picture;
	const uint32_t i = (uint32_t)step->buffer;
	uint64_t clean = 0, lock = 0, copy = 0;

	/* What the frame does not fill is black, not what the buffer held. */
	if ((p->copy_w < p->scan_w || p->copy_h < p->scan_h) &&
	    (fHeld[i].w != p->copy_w || fHeld[i].h != p->copy_h)) {
		fScreen->black(i, p->scan_w, p->scan_h);
	}
	fHeld[i].w = p->copy_w;
	fHeld[i].h = p->copy_h;
	if (fScreen->byGpu() && frame->format == kFormatBGRA) {
		int rc = dtv_v3d_present_to(kScreenFirstTarget + i, kScreenBeside, frame->desc,
					    frame->offset, frame->stride, p->copy_w, p->copy_h, &clean,
					    &lock, &copy);
		if (rc == 0) {
			fGpuFailures = 0;
			fCost.gpu++;
			fCost.clean += clean;
			fCost.lock += lock;
			fCost.copy += copy;
			return true;
		}
		fGpuFailures++;
		if (dtvScreenLogDue(&fGpuLog)) {
			dtvScreenLog("the GPU did not copy a frame (%d), the processor does (%u in all)",
				     rc, fGpuLog);
		}
		if (fGpuFailures >= kGpuGiveUp) {
			dtvScreenLog("%u in a row: the GPU is asked no more", fGpuFailures);
			fScreen->gpuGivenUp();
		}
	}
	return copyByProcessor(step);
}

/* By words, and never the kernel's memcpy: it may fault on memory that is mapped write-combined
 * (DtvMobileFramebuffer.cpp, dtvCursorErase). */
bool DtvScreenFramebuffer::copyByProcessor(const Step *step)
{
	const DtvScreenFrame *frame = &step->frame;
	const uint32_t width = step->picture.copy_w;
	IOMemoryMap *map = frame->desc->map(kIOMapReadOnly);

	if (map == nullptr) {
		return false;
	}
	for (uint32_t y = 0; y < step->picture.copy_h; y++) {
		const volatile uint32_t *from = (const volatile uint32_t *)(
		    (const uint8_t *)map->getAddress() + frame->offset + (uint64_t)y * frame->stride);
		volatile uint32_t *to = (volatile uint32_t *)(
		    fScreen->buffer((uint32_t)step->buffer) + (uint64_t)y * fScreen->pitch());
		uint32_t x = 0;

		if (frame->format == kFormatL10R) {
			for (; x < width; x++) {
				uint32_t p = from[x];

				to[x] = ((p >> 6) & 0xff0000u) | ((p >> 4) & 0xff00u) | ((p >> 2) & 0xffu);
			}
			continue;
		}
		if (((uintptr_t)from & 7) == 0) { /* (a row of a buffer always is) */
			for (; x + 1 < width; x += 2) {
				*(volatile uint64_t *)(to + x) = *(const volatile uint64_t *)(from + x);
			}
		}
		for (; x < width; x++) {
			to[x] = from[x];
		}
	}
	map->release();
	return true;
}

/* dtvfbcost=N: what the frames cost, a line every N seconds that had some. */
void DtvScreenFramebuffer::sayCost(void)
{
	uint64_t now = mach_absolute_time();
	uint32_t n = fCost.shown, gpu = fCost.gpu;

	if (fCostEvery == 0 || (fCost.since != 0 &&
	    micros(now - fCost.since) < (uint64_t)fCostEvery * 1000000)) {
		return;
	}
	if (fCost.since != 0 && n != 0) {
		dtvScreenLog("cost over %llu ms: %u frames shown, %u replaced, %u dropped, armed after "
			     "%llu us, %u ms for a buffer; gpu %u: clean %llu us wait %llu us copy %llu us",
			     micros(now - fCost.since) / 1000, n, fCost.replaced, fCost.dropped,
			     micros(fCost.age) / n, fCost.waits, gpu,
			     gpu != 0 ? fCost.clean / 1000 / gpu : 0,
			     gpu != 0 ? fCost.lock / 1000 / gpu : 0,
			     gpu != 0 ? fCost.copy / 1000 / gpu : 0);
	}
	bzero(&fCost, sizeof(fCost));
	fCost.since = now;
}

/* --- The cursor: layer 1 (the gate held) ------------------------------------------------------------ */

/* The image, premultiplied BGRA, read when its surface is another or was written. */
bool DtvScreenFramebuffer::cursorRead(IOSurface *surface)
{
	const uint64_t width = surface->getWidth(), height = surface->getHeight();
	const uint64_t stride = surface->getBytesPerRow(), offset = surface->getBaseOffset();
	const uint32_t w = width < kCursorMax ? (uint32_t)width : (uint32_t)kCursorMax;
	const uint32_t h = height < kCursorMax ? (uint32_t)height : (uint32_t)kCursorMax;
	bool ok = false;

	if (surface->isTiled() || surface->getPlaneCount() > 1 ||
	    surface->getPixelFormat() != kFormatBGRA || w == 0 || h == 0) {
		return false;
	}
	surface->prepare();
	IOMemoryDescriptor *desc = surface->getMemoryDescriptor();
	IOMemoryMap *map = desc != nullptr ? desc->map(kIOMapReadOnly) : nullptr;
	if (map != nullptr) {
		ok = offset + (uint64_t)(h - 1) * stride + 4ull * w <= map->getSize();
		for (uint32_t y = 0; ok && y < h; y++) {
			memcpy(fCursor + (size_t)y * kCursorMax,
			       (const uint8_t *)map->getAddress() + offset + y * stride, (size_t)w * 4);
		}
		map->release();
	}
	surface->complete();
	if (ok) {
		fCursorW = w;
		fCursorH = h;
	}
	return ok;
}

/* What a swap says of the cursor; true when what is on the screen must change. */
bool DtvScreenFramebuffer::cursorNote(const uint8_t *req, uint32_t layers)
{
	IOSurface *surface = *(IOSurface *const *)(req + kSwap_Surface1);
	bool was = fCursorVisible;
	int32_t x = 0, y = 0;

	if ((layers & 2) == 0 || fCursor == nullptr || fCursorSave == nullptr) {
		return false;
	}
	if (surface == nullptr) {
		fCursorVisible = false;
		return was;
	}
	memcpy(&x, req + kSwap_Layer1X, sizeof(x));
	memcpy(&y, req + kSwap_Layer1Y, sizeof(y));
	uint32_t id = surface->getSurfaceID();
	uint32_t lock = surface->getLockSeed(), unlock = surface->getUnlockSeed();
	bool changed = !fCursorKnown || surface != fCursorSurface || id != fCursorID ||
	    lock != fCursorLock || unlock != fCursorUnlock;
	if (changed) {
		fCursorKnown = cursorRead(surface);
		fCursorSurface = surface;
		fCursorID = id;
		fCursorLock = lock;
		fCursorUnlock = unlock;
	}
	changed = changed || x != fCursorX || y != fCursorY || was != fCursorKnown;
	fCursorX = x;
	fCursorY = y;
	fCursorVisible = fCursorKnown;
	return changed;
}

/* The pixels that the cursor covers, back in the buffer shown. */
void DtvScreenFramebuffer::cursorErase(void)
{
	if (!fCursorSaved || fFront < 0) {
		fCursorSaved = false;
		return;
	}
	for (uint32_t row = 0; row < fSaved.h; row++) {
		volatile uint32_t *to = (volatile uint32_t *)(fScreen->buffer((uint32_t)fFront) +
		    (uint64_t)(fSaved.y + row) * fScreen->pitch()) + fSaved.x;
		const uint32_t *from = fCursorSave + (size_t)row * kCursorMax;

		for (uint32_t col = 0; col < fSaved.w; col++) {
			to[col] = from[col];
		}
	}
	fCursorSaved = false;
}

/* The cursor over the buffer shown, cut to the picture, what it covers kept.  macOS gives its place on
 * the display; the picture may be scaled to that, the cursor with it. */
void DtvScreenFramebuffer::cursorDraw(void)
{
	if (!fCursorVisible || fFront < 0) {
		return;
	}
	const int64_t left = fShownRect.w == 0 ? fCursorX
	    : dtv_modes_to_picture(fCursorX, fShownRect.x, fShownRect.w, fShownW);
	const int64_t top = fShownRect.h == 0 ? fCursorY
	    : dtv_modes_to_picture(fCursorY, fShownRect.y, fShownRect.h, fShownH);
	const int64_t x0 = left < 0 ? 0 : left, y0 = top < 0 ? 0 : top;
	const int64_t x1 = left + fCursorW < fShownW ? left + fCursorW : fShownW;
	const int64_t y1 = top + fCursorH < fShownH ? top + fCursorH : fShownH;

	if (x0 >= x1 || y0 >= y1) {
		return;
	}
	fSaved.x = (uint32_t)x0;
	fSaved.y = (uint32_t)y0;
	fSaved.w = (uint32_t)(x1 - x0);
	fSaved.h = (uint32_t)(y1 - y0);
	for (uint32_t row = 0; row < fSaved.h; row++) {
		volatile uint32_t *to = (volatile uint32_t *)(fScreen->buffer((uint32_t)fFront) +
		    (uint64_t)(y0 + row) * fScreen->pitch()) + x0;
		const uint32_t *from = fCursor + (size_t)(y0 + row - top) * kCursorMax + (x0 - left);
		uint32_t *save = fCursorSave + (size_t)row * kCursorMax;

		for (uint32_t col = 0; col < fSaved.w; col++) {
			uint32_t under = to[col], over = from[col], alpha = over >> 24, out = 0;

			save[col] = under;
			if (alpha == 0) {
				continue;
			}
			for (unsigned shift = 0; shift < 24; shift += 8) {
				uint32_t c = ((over >> shift) & 0xffu) +
				    ((under >> shift) & 0xffu) * (255u - alpha) / 255u;
				out |= (c > 255u ? 255u : c) << shift;
			}
			to[col] = out;
		}
	}
	__asm__ volatile("dsb sy" ::: "memory"); /* out of the write buffers, to the panel */
	fCursorSaved = true;
}
