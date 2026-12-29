/*
 * Who runs a queue, as the libdispatch of macOS 27 tells the kernel: a thread that waits in
 * dispatch_sync() gives a guess of the owner with a bit of its own (0x200 of a workloop's fflags),
 * that the published kernel does not know.  Taken for an ordinary wake, the guess stayed in the
 * kernel, and the next wait of the guessed thread came back at once, before its turn: two blocks of
 * a serial queue at a time, a queue that stops for ever, or a crash in libdispatch, from two threads
 * of different priorities on.
 *
 *   xcrun clang -arch arm64 -o wait_owner_guest wait_owner_guest.c
 *
 * Run it on a Mac and on the Pi, and compare: wait_owner_guest.expected is the answer of a Mac
 * (macOS 27.0.1).
 */
#include <dispatch/dispatch.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* The kevent of a workloop: not in the public headers. */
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

enum {
	WORKLOOP = -17,
	ADD = 0x1, DELETE = 0x2, ENABLE = 0x4, DISABLE = 0x8,
	REQUEST = 0x1, WAIT = 0x4, WAKE = 0x8, END = 0x20, DISCOVER = 0x80, STALE_OK = 0x100, GUESS = 0x200,
};

static uint64_t queue_state;     /* stands for the queue's: its owner's name is in the low half */
static uint64_t queue_id;

/* One change; 0, or the error that the kernel gives back. */
static int
tell(uint32_t ident, uint16_t flags, uint32_t fflags, uint64_t value, int32_t qos)
{
	struct event event = {.ident = ident, .filter = WORKLOOP, .flags = flags, .qos = qos,
	    .udata = queue_id, .fflags = fflags};

	if (fflags & DISCOVER) {
		event.ext[1] = (uint64_t)&queue_state;
		event.ext[2] = ~0ull;
		event.ext[3] = value;
	}
	int count = kevent_id(queue_id, &event, 1, &event, 1, NULL, NULL, 0x403);
	return count < 0 ? errno : count == 0 ? 0 : (int)event.data;
}

static void
say(const char *what, int error)
{
	printf("%s: %d\n", what, error);
}

static _Atomic int step;
static _Atomic uint32_t helper_name;
static double waited;

static double
now(void)
{
	return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
}

/* The thread that is guessed: it waits when it is told to. */
static void *
helper(void *unused)
{
	(void)unused;
	helper_name = pthread_mach_thread_np(pthread_self());
	while (step == 0) {
		usleep(1000);
	}
	double before = now();
	int error = tell(helper_name, ADD | DISABLE, WAIT, 0, 0);
	waited = error ? -1 : now() - before;
	step = 2;
	while (step == 2) {
		usleep(1000);
	}
	return NULL;
}

static void
protocol(void)
{
	pthread_t thread;

	pthread_create(&thread, NULL, helper, NULL);
	while (helper_name == 0) {
		usleep(1000);
	}
	uint32_t name = helper_name;
	queue_id = (uint64_t)&queue_state;
	queue_state = name & ~3u;
	const uint32_t guess = WAKE | DISCOVER | STALE_OK | GUESS;

	say("a guess", tell(name, ADD | DISABLE, guess, queue_state, 0));
	say("then its line is there", tell(name, DELETE | ENABLE, WAKE | END, 0, 0));
	say("a guess that comes too late", tell(name, ADD | DISABLE, guess, queue_state + 4, 0));
	say("then its line is there", tell(name, DELETE | ENABLE, WAKE | END, 0, 0));
	say("a guess without looking for the owner", tell(name, ADD | DISABLE, WAKE | GUESS, 0, 0));
	say("a guess that ends an ownership", tell(name, ADD | DISABLE, guess | END, queue_state, 0));
	say("a guess with a priority", tell(name, ADD | DISABLE, guess, queue_state, 0x10ff));
	say("a request for a thread with a guess", tell((uint32_t)queue_id, ADD | ENABLE, REQUEST | GUESS, 0, 0x10ff));
	uint32_t self = pthread_mach_thread_np(pthread_self());
	uint64_t of_helper = queue_state;
	say("an owner that is known", tell(name, ADD | DISABLE, WAKE | DISCOVER, of_helper, 0));
	queue_state = self & ~3u;
	int refused = 0;
	for (int i = 0; i < 1000; i++) {    /* each one once took a reference of the owner's away */
		refused += tell(self, ADD | DISABLE, guess, queue_state, 0) != 0;
	}
	say("a thousand guesses of another", refused);
	queue_state = of_helper;
	say("then the owner's line is there", tell(name, DELETE | ENABLE, WAKE | END, 0, 0));
	say("a wake before the wait", tell(name, ADD | DISABLE, WAKE | DISCOVER, queue_state, 0));
	say("a guess after it", tell(name, ADD | DISABLE, guess, queue_state, 0));
	say("then its line is there", tell(name, DELETE | ENABLE, WAKE | END, 0, 0));

	say("a guess", tell(name, ADD | DISABLE, guess, queue_state, 0));
	step = 1;
	usleep(200000);
	int early = step == 2;
	int error = tell(name, ADD | DISABLE, WAKE, 0, 0);
	while (step != 2) {
		usleep(1000);
	}
	printf("the guessed thread's next wait: %s, wake %d\n",
	    waited < 0 ? "refused" : early || waited < 0.1 ? "back at once" : "until it is woken", error);
	say("then its line is there", tell(name, DELETE | ENABLE, WAKE | END, 0, 0));
	step = 3;
	pthread_join(thread, NULL);
}

/* The same as programs do it: threads of different priorities that wait for one serial queue. */
static dispatch_queue_t serial, above[2];
static _Atomic int stop, inside, nested;
static _Atomic long early, together, blocks;
static long counted;

struct turn {
	long want, got;
};

static void
block(void *argument)
{
	struct turn *turn = argument;

	if (atomic_fetch_add(&inside, 1) != 0) {
		together++;
	}
	counted++;
	blocks++;
	turn->got = turn->want;
	atomic_fetch_sub(&inside, 1);
}

static void *
waiter(void *argument)
{
	static const qos_class_t classes[] = {QOS_CLASS_USER_INTERACTIVE, QOS_CLASS_USER_INITIATED,
	    QOS_CLASS_DEFAULT, QOS_CLASS_UTILITY};

	pthread_set_qos_class_self_np(classes[(long)argument % 4], 0);
	for (long i = 0; !stop; i++) {
		struct turn turn = {i, -1};
		dispatch_sync_f(nested ? above[(i ^ (long)argument) & 1] : serial, &turn, block);
		if (turn.got != turn.want) {
			early++;
		}
		memset(&turn, 0xa5, sizeof(turn));
	}
	return NULL;
}

static void
threads(int count)
{
	pthread_t thread[8];

	stop = 0;
	for (long i = 0; i < count; i++) {
		pthread_create(&thread[i], NULL, waiter, (void *)i);
	}
	sleep(1);
	stop = 1;
	for (int i = 0; i < count; i++) {
		pthread_join(thread[i], NULL);
	}
}

/* A stop or a crash is said, not left to the reader. */
static void
fault(int signal)
{
	static const char stopped[] = "wait_owner_guest: a queue stopped for ever\n";
	static const char crashed[] = "wait_owner_guest: a crash in a wait\n";

	if (signal == SIGALRM) {
		(void)!write(STDOUT_FILENO, stopped, sizeof(stopped) - 1);
	} else {
		(void)!write(STDOUT_FILENO, crashed, sizeof(crashed) - 1);
	}
	_exit(1);
}

int
main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	for (const int *s = (const int[]){SIGALRM, SIGTRAP, SIGSEGV, SIGBUS, SIGILL, 0}; *s; s++) {
		signal(*s, fault);
	}
	alarm(10);
	protocol();
	serial = dispatch_queue_create("wait_owner_guest", DISPATCH_QUEUE_SERIAL);
	for (int i = 0; i < 2; i++) {
		above[i] = dispatch_queue_create_with_target("wait_owner_guest above", DISPATCH_QUEUE_SERIAL, serial);
	}
	for (int round = 0; round < 10; round++) {
		alarm(10);
		nested = round & 1;
		threads(2 + round % 7);
	}
	printf("waits: %s, %ld early, %ld together, %ld lost\n", blocks > 100000 ? "many" : "few", early,
	    together, blocks - counted);
	printf("wait_owner_guest: end\n");
	return 0;
}
