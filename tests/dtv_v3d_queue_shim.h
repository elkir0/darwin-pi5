/*
 * The few kernel calls iokit/Kernel/arm/DtvV3DQueue.cpp makes, over pthreads, so that the
 * file itself runs on the host (tests/dtv_v3d_queue_threads.cpp).  tests/test_dtv_v3d_queue.py
 * makes each header the file includes a line that includes this one.
 *
 * A sleep is the kernel's: the event is asserted under the lock, a wake-up reaches the threads
 * asleep on its event and no other, and nothing else ends the sleep but its deadline and,
 * for an interruptible one, the death of the thread (shim_kill()).  A wake-up forgotten in the
 * file is thus a thread that sleeps for ever here too.  shim_wakeups counts the wake-ups that
 * reached a sleeping thread, for the shape test of dtv_v3d_queue_threads.cpp; each shim_self
 * also counts its own thread's wake-ups (wakeups), so a test can prove that its waiter did
 * sleep and was woken, and by how many wake-ups.  Both are read under the lock.
 */

#ifndef DTV_V3D_QUEUE_SHIM_H
#define DTV_V3D_QUEUE_SHIM_H

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#undef __unused
#define __unused __attribute__((unused))
/* The host's own headers may have some of these names (macOS): these are the kernel's. */
#define thread_t shim_thread_t
#define wait_result_t shim_wait_result_t
#define wait_interrupt_t shim_wait_interrupt_t
#define mach_absolute_time shim_absolute_time
#define vm_size_t size_t

typedef int IOReturn;
typedef int wait_result_t;
typedef int wait_interrupt_t;
typedef pthread_t *thread_t;
#define kIOReturnSuccess 0
#define kIOReturnBusy 1
#define kIOReturnNotOpen 2
#define kIOReturnAborted 3
#define kIOReturnTimeout 4
#undef KERN_SUCCESS
#define KERN_SUCCESS 0
#undef THREAD_NULL
#define THREAD_NULL nullptr
#define THREAD_AWAKENED 0
#define THREAD_TIMED_OUT 1
#define THREAD_INTERRUPTED 2
#define THREAD_UNINT 0
#define THREAD_INTERRUPTIBLE 1

struct IOLock {
	pthread_mutex_t mutex;
};

/* A thread of the test, as the shim knows it. */
struct shim_self {
	bool killed; /* under the lock it sleeps with */
	struct shim_sleep *sleep;
	uint64_t wakeups; /* wake-ups that reached this thread's sleep, under the lock */
};

struct shim_sleep {
	struct shim_sleep *next;
	const void *event;
	pthread_cond_t cond;
	bool interruptible;
	bool done;
	wait_result_t result;
	struct shim_self *self; /* the thread asleep on it, NULL for the worker's */
};

extern thread_local struct shim_self *shim_self;
extern struct IOLock *shim_lock; /* the one lock of the file */
extern struct shim_sleep *shim_sleeps;
extern uint64_t shim_wakeups;    /* wake-ups that reached a sleeping thread */

static inline uint64_t shim_absolute_time(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns)
{
	*ns = t;
}

static inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t)
{
	*t = ns;
}

static inline void IODelay(unsigned us)
{
	usleep(us);
}

static inline void nanoseconds_to_deadline(uint64_t ns, uint64_t *deadline)
{
	*deadline = shim_absolute_time() + ns;
}

static inline IOLock *IOLockAlloc(void)
{
	IOLock *lock = (IOLock *)malloc(sizeof(*lock));

	pthread_mutex_init(&lock->mutex, nullptr);
	shim_lock = lock;
	return lock;
}

static inline void IOLockFree(IOLock *lock)
{
	shim_lock = nullptr;
	pthread_mutex_destroy(&lock->mutex);
	free(lock);
}

static inline void IOLockLock(IOLock *lock)
{
	pthread_mutex_lock(&lock->mutex);
}

static inline void IOLockUnlock(IOLock *lock)
{
	pthread_mutex_unlock(&lock->mutex);
}

static inline int IOLockSleepDeadline(IOLock *lock, void *event, uint64_t deadline, int how)
{
	struct shim_sleep sleep = {};
	struct shim_sleep **link;

	if (how != THREAD_UNINT && shim_self != nullptr && shim_self->killed)
		return THREAD_INTERRUPTED;
	sleep.event = event;
	sleep.interruptible = how != THREAD_UNINT;
	sleep.self = shim_self;
	pthread_cond_init(&sleep.cond, nullptr);
	sleep.next = shim_sleeps;
	shim_sleeps = &sleep;
	if (shim_self != nullptr)
		shim_self->sleep = &sleep;
	while (!sleep.done) {
		if (deadline == 0) {
			pthread_cond_wait(&sleep.cond, &lock->mutex);
		} else {
			struct timespec ts;

			ts.tv_sec = (time_t)(deadline / 1000000000ULL);
			ts.tv_nsec = (long)(deadline % 1000000000ULL);
			if (pthread_cond_timedwait(&sleep.cond, &lock->mutex, &ts) == ETIMEDOUT &&
			    !sleep.done) {
				sleep.done = true;
				sleep.result = THREAD_TIMED_OUT;
			}
		}
	}
	if (shim_self != nullptr)
		shim_self->sleep = nullptr;
	for (link = &shim_sleeps; *link != &sleep; link = &(*link)->next)
		;
	*link = sleep.next;
	pthread_cond_destroy(&sleep.cond);
	return sleep.result;
}

static inline int IOLockSleep(IOLock *lock, void *event, int how)
{
	return IOLockSleepDeadline(lock, event, 0, how);
}

static inline void IOLockWakeup(IOLock *lock __unused, void *event, bool one)
{
	for (struct shim_sleep *s = shim_sleeps; s != nullptr; s = s->next) {
		if (s->event == event && !s->done) {
			s->done = true;
			s->result = THREAD_AWAKENED;
			shim_wakeups++;
			if (s->self != nullptr)
				s->self->wakeups++;
			pthread_cond_signal(&s->cond);
			if (one)
				break;
		}
	}
}

/* The process of a thread is killed: thread_abort(). */
static inline void shim_kill(struct shim_self *self)
{
	pthread_mutex_lock(&shim_lock->mutex);
	self->killed = true;
	if (self->sleep != nullptr && self->sleep->interruptible && !self->sleep->done) {
		self->sleep->done = true;
		self->sleep->result = THREAD_INTERRUPTED;
		pthread_cond_signal(&self->sleep->cond);
	}
	pthread_mutex_unlock(&shim_lock->mutex);
}

typedef void (*shim_continue_t)(void *, wait_result_t);

struct shim_start {
	shim_continue_t run;
	void *arg;
};

static inline void *shim_run(void *arg)
{
	struct shim_start start = *(struct shim_start *)arg;

	free(arg);
	start.run(start.arg, 0);
	return nullptr;
}

static inline int kernel_thread_start(shim_continue_t run, void *arg, thread_t *out)
{
	struct shim_start *start = (struct shim_start *)malloc(sizeof(*start));
	pthread_t thread;

	start->run = run;
	start->arg = arg;
	*out = nullptr;
	if (pthread_create(&thread, nullptr, shim_run, start) != 0) {
		free(start);
		return 1;
	}
	pthread_detach(thread);
	return KERN_SUCCESS;
}

static inline thread_t current_thread(void)
{
	return nullptr;
}

static inline int thread_terminate(thread_t thread __unused)
{
	return KERN_SUCCESS;
}

#define thread_set_thread_name(thread, name) ((void)(thread))
#define thread_deallocate(thread) ((void)(thread))

#define IOMallocType(type) ((type *)calloc(1, sizeof(type)))
#define IOFreeType(p, type) free((type *)(p))
#define IOFreeData(p, size) ((void)(size), free(p))

static inline void __attribute__((format(printf, 1, 2))) IOLog(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

#endif /* DTV_V3D_QUEUE_SHIM_H */
