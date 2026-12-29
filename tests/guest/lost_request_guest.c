/*
 * A thread that was asked for, and that comes with empty hands: macOS 27.0.1 to 27.2.1.
 *
 * A thread that waits in dispatch_sync() tells the kernel its guess of who runs the queue (0x200 of
 * a workloop's fflags, see wait_owner_guest.c).  The kernel takes the guess although a thread was
 * asked for and has not come yet.  While an owner is known no event is given out: the thread comes,
 * gets nothing and leaves, and the same request made again calls nobody.  When the guess was wrong,
 * all who wait for that queue wait for ever.  It is a race of a few microseconds in programs; here
 * both are sent in one call, so that it happens each time.
 *
 *   xcrun clang -arch arm64 -o lost_request_guest lost_request_guest.c
 *
 * A Mac (macOS 27.0.1) fails.  The program takes the place of libdispatch in its own process, for
 * the threads that the kernel sends.
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

struct event {
	uint64_t ident;
	int16_t filter;
	uint16_t flags;
	int32_t qos;
	uint64_t udata;
	uint32_t fflags, xflags;
	int64_t data;
	uint64_t ext[4];
};
int kevent_id(uint64_t id, const struct event *changes, int nchanges, struct event *events,
    int nevents, void *data_out, size_t *data_available, unsigned int flags);
int _pthread_workqueue_init_with_workloop(void (*work)(unsigned long), void (*events)(void **, int *),
    void (*workloop)(uint64_t *, void **, int *), int offset, int flags);

enum {
	WORKLOOP = -17,
	ADD = 0x1, DELETE = 0x2, ENABLE = 0x4, DISABLE = 0x8,
	REQUEST = 0x1, WAKE = 0x8, UPDATE_QOS = 0x10, DISCOVER = 0x80, STALE_OK = 0x100, GUESS = 0x200,
	DEFAULT_QOS = 0x10ff,
};

static uint64_t state;                  /* stands for the queue's: who runs it, and "enqueued" */
static uint64_t queues[2];
static _Atomic uint32_t other;          /* the thread that is guessed */
static _Atomic int came, with_event, done;

static void
work(unsigned long unused)
{
	(void)unused;
}

static void
no_events(void **events, int *count)
{
	(void)events;
	*count = 0;
}

/* A thread of the kernel's: it takes the request away when it was given it. */
static void
workloop(uint64_t *id, void **events, int *count)
{
	(void)id;
	came++;
	if (*count > 0) {
		struct event *event = *events;
		with_event++;
		event->flags = DELETE;
		event->fflags = REQUEST;
		event->ext[1] = 0;
		*count = 1;
	}
}

static void *
bystander(void *unused)
{
	(void)unused;
	other = pthread_mach_thread_np(pthread_self());
	while (!done) {
		usleep(1000);
	}
	return NULL;
}

static struct event
request(uint64_t id)
{
	return (struct event){.ident = id, .filter = WORKLOOP, .flags = ADD | ENABLE, .qos = DEFAULT_QOS,
	    .udata = id, .fflags = REQUEST | UPDATE_QOS | STALE_OK, .ext = {0, (uint64_t)&state, 1, state}};
}

static struct event
guess(uint64_t id)
{
	return (struct event){.ident = other, .filter = WORKLOOP, .flags = ADD | DISABLE, .udata = id,
	    .fflags = WAKE | DISCOVER | STALE_OK | GUESS, .ext = {0, (uint64_t)&state, 0, state}};
}

static int
served(const char *what, uint64_t id, struct event *changes, int count)
{
	came = with_event = 0;
	int result = kevent_id(id, changes, count, changes, count, NULL, NULL, 0x403);
	for (int i = 0; i < 300 && !with_event; i++) {
		usleep(1000);
	}
	printf("%s: %s\n", what, result ? "refused" : with_event ? "a thread came for it" :
	    came ? "a thread came, with empty hands" : "nobody came");
	return result == 0 && with_event;
}

int
main(void)
{
	pthread_t thread;
	struct event changes[2];
	int right = 1;

	if (_pthread_workqueue_init_with_workloop(work, no_events, workloop, 0, 0) != 0) {
		printf("lost_request_guest: the threads of the kernel are not to be had\n");
		return 2;
	}
	pthread_create(&thread, NULL, bystander, NULL);
	while (!other) {
		usleep(1000);
	}
	state = (other & ~3u) | 1;

	changes[0] = request((uint64_t)&queues[0]);
	right &= served("a request", (uint64_t)&queues[0], changes, 1);
	changes[0] = request((uint64_t)&queues[1]);
	changes[1] = guess((uint64_t)&queues[1]);
	int first = served("a request and a guess", (uint64_t)&queues[1], changes, 2);
	if (!first) {
		changes[0] = request((uint64_t)&queues[1]);
		(void)served("the same request again", (uint64_t)&queues[1], changes, 1);
	}
	right &= first;
	done = 1;
	pthread_join(thread, NULL);
	printf("lost_request_guest: %s\n", right ? "right" : "THE REQUEST IS LOST");
	return !right;
}
