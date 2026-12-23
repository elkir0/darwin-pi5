/*
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2, media/hevc/src/software.c);
 * SPDX-License-Identifier: MIT
 *
 * Changed here: nothing but this comment.
 */
#include "software.h"
#include <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/time.h>

#define FUNCTIONS(X) \
    X(VTDecompressionSessionCreate) X(VTDecompressionSessionDecodeFrame) X(VTDecompressionSessionWaitForAsynchronousFrames) \
    X(VTDecompressionSessionInvalidate) X(VTSessionCopyProperty) X(CMVideoFormatDescriptionCreateFromHEVCParameterSets) \
    X(CMBlockBufferCreateWithMemoryBlock) X(CMSampleBufferCreateReady) X(CMSetAttachment)
#define STRINGS(X) \
    X(kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder) X(kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder) \
    X(kCMSampleBufferAttachmentKey_ResetDecoderBeforeDecoding)
static struct {
#define X(name) __typeof__(&name) name;
    FUNCTIONS(X)
#undef X
#define X(name) const CFStringRef *name;
    STRINGS(X)
#undef X
} vt;
static pthread_key_t making;            // not a thread variable: the arm64e conversion knows none

static void make_key(void) { pthread_key_create(&making, 0); }
bool mhs_resolve(void) {
#define X(name) if (!(*(void **)&vt.name = dlsym(RTLD_DEFAULT, #name))) return false;
    FUNCTIONS(X)
    STRINGS(X)
#undef X
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    return pthread_once(&once, make_key) == 0;
}
bool mhs_making(void) { return pthread_getspecific(making) != 0; }

struct mhs {
    VTDecompressionSessionRef session;
    CMVideoFormatDescriptionRef format;
    pthread_mutex_t lock;
    pthread_cond_t change;
    uint64_t number;
    struct kept *owed;                  // refused samples, whose callback might still come
};

static void finished(void *context, void *source, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime time, CMTime duration) {
    (void)flags; (void)time; (void)duration;
    struct mhs *s = context;
    struct kept *k = source;
    pthread_mutex_lock(&s->lock);
    const bool first = !k->done;
    if (first) {
        k->image = image ? (void *)CFRetain(image) : 0;
        k->status = status;
        k->done = true;
        pthread_cond_broadcast(&s->change);
    }
    pthread_mutex_unlock(&s->lock);
    if (first) kept_release(k);
}
static void unkeep(void *k, void *block, size_t size) { (void)block; (void)size; kept_release(k); }

struct mhs *mhs_open(const struct kept *first, CFDictionaryRef attributes) {
    static atomic_ullong numbers;
    if (!first->sets) return 0;
    struct mhs *s = calloc(1, sizeof *s);
    if (!s) return 0;
    pthread_mutex_init(&s->lock, 0);
    pthread_cond_init(&s->change, 0);
    s->number = atomic_fetch_add(&numbers, 1) + 1;
    const void *key = *vt.kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder, *no = kCFBooleanFalse;
    CFDictionaryRef specification = CFDictionaryCreate(0, &key, &no, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    // Always hvc1, for which Apple has a decoder. It takes sets inside the samples as well.
    OSStatus r = vt.CMVideoFormatDescriptionCreateFromHEVCParameterSets(0, first->sets->count, first->sets->nal, first->sets->size, (int)first->length, 0, &s->format);
    const VTDecompressionOutputCallbackRecord callback = {finished, s};
    pthread_setspecific(making, s);
    if (!r) r = vt.VTDecompressionSessionCreate(0, s->format, specification, attributes, &callback, &s->session);
    pthread_setspecific(making, 0);
    CFRelease(specification);
    CFTypeRef hardware = 0;
    if (!r && !vt.VTSessionCopyProperty(s->session, *vt.kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, 0, &hardware) && hardware == kCFBooleanTrue) r = -1;
    if (hardware) CFRelease(hardware);
    if (r) { mhs_close(s); return 0; }
    return s;
}
void mhs_give(struct mhs *s, struct kept *k, bool hidden, bool reset) {
    static const CMTime unknown;
    if (k->image) CFRelease(k->image);
    k->image = 0;
    k->done = false;
    k->given = s->number;
    CMBlockBufferRef block = 0;
    CMSampleBufferRef sample = 0;
    const CMBlockBufferCustomBlockSource owner = {.version = kCMBlockBufferCustomBlockSourceVersion, .FreeBlock = unkeep, .refCon = k};
    const CMSampleTimingInfo time = {unknown, {(int64_t)k->number, 1000, kCMTimeFlags_Valid, 0}, unknown};
    kept_retain(k);                     // for the block, the decoder may hold on to it
    OSStatus r = vt.CMBlockBufferCreateWithMemoryBlock(0, k->data, k->size, 0, &owner, 0, k->size, 0, &block);
    if (r) kept_release(k);
    if (!r) r = vt.CMSampleBufferCreateReady(0, block, s->format, 1, 1, &time, 1, &k->size, &sample);
    if (!r && reset) vt.CMSetAttachment(sample, *vt.kCMSampleBufferAttachmentKey_ResetDecoderBeforeDecoding, kCFBooleanTrue, kCMAttachmentMode_ShouldPropagate);
    kept_retain(k);                     // for the callback
    if (!r) r = vt.VTDecompressionSessionDecodeFrame(s->session, sample, kVTDecodeFrame_EnableAsynchronousDecompression | (hidden ? kVTDecodeFrame_DoNotOutputFrame : 0), k, 0);
    if (r) {
        // Nobody says whether the callback still comes. Keep the reference until the session is gone.
        pthread_mutex_lock(&s->lock);
        if (!k->done) { k->done = true; k->status = r; k->later = s->owed; s->owed = k; }
        pthread_mutex_unlock(&s->lock);
    }
    if (sample) CFRelease(sample);
    if (block) CFRelease(block);
}
void *mhs_take(struct mhs *s, struct kept *k, int32_t *status) {
    pthread_mutex_lock(&s->lock);
    if (!k->done) {
        struct timeval now;
        gettimeofday(&now, 0);
        struct timespec until = {now.tv_sec, now.tv_usec * 1000 + 50000000};
        if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
        while (!k->done && !pthread_cond_timedwait(&s->change, &s->lock, &until)) {}
    }
    if (!k->done) {     // it may wait for more input
        pthread_mutex_unlock(&s->lock);
        vt.VTDecompressionSessionWaitForAsynchronousFrames(s->session);
        pthread_mutex_lock(&s->lock);
    }
    *status = k->done ? k->status : kVTVideoDecoderMalfunctionErr;
    void *image = k->done ? k->image : 0;
    if (k->done) k->image = 0;
    pthread_mutex_unlock(&s->lock);
    return image;
}
void mhs_close(struct mhs *s) {
    if (s->session) {
        vt.VTDecompressionSessionWaitForAsynchronousFrames(s->session);
        vt.VTDecompressionSessionInvalidate(s->session);
        CFRelease(s->session);
    }
    if (s->format) CFRelease(s->format);
    while (s->owed) { struct kept *k = s->owed; s->owed = k->later; kept_release(k); }
    pthread_cond_destroy(&s->change);
    pthread_mutex_destroy(&s->lock);
    free(s);
}
