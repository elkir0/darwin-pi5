/*
 * dtv-pthread: pthread_create(3) on a DarwinTV kernel, by what it does in the
 * kernel: bsdthread_register(2) once, bsdthread_create(2) a thread, each thread
 * ending itself with bsdthread_terminate(2) (dtv_pthread.h).  Three threads are
 * made; each prints the identifier the kernel gives it and returns the square of
 * its number, and the program joins them and checks the three results.
 *
 * Apple's libpthread does the same calls and more around them (its own
 * descriptor and thread-local storage, psynch waits to join); it does not build
 * here, for it needs the internal SDK's headers.
 */

#include "dtv_pthread.h"

static long
square(long n)
{
	return n * n;
}

static void *
worker(void *arg)
{
	long n = (long)arg;
	long id = (long)scall(SYS_THREAD_SELFID, 0, 0, 0, 0, 0, 0);

	dtv_printf("dtv-pthread: thread %ld runs, kernel thread 0x%lx\n", n, id);
	return (void *)square(n);
}

int
main(void)
{
	static struct dtv_thread threads[3];
	static const long numbers[3] = { 3, 4, 5 };
	void *result;
	long i;
	long failures = 0;

	for (i = 0; i < 3; i++) {
		if (dtv_pthread_create(&threads[i], worker, (void *)numbers[i]) < 0) {
			failures++;
		}
	}
	for (i = 0; i < 3; i++) {
		if (threads[i].done == 0 && threads[i].fun == NULL) {
			continue; /* never made */
		}
		result = dtv_pthread_join(&threads[i], NULL);
		if ((long)result != square(numbers[i])) {
			dtv_printf("dtv-pthread: thread %ld answered %ld\n", numbers[i], (long)result);
			failures++;
		}
	}
	dtv_printf("dtv-pthread: %ld of 3 threads failed\n", failures);
	return failures == 0 ? 0 : 1;
}
