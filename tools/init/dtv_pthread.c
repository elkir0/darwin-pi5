/*
 * dtv_pthread.c: the threads of dtv_pthread.h.
 *
 * What the kernel takes from a process that makes threads is in
 * kern/kern_support.c of libpthread (libpthread-514.100.2, linked into the
 * kernel image): bsdthread_register() and bsdthread_create() (bsd/kern/syscalls.master),
 * and the thread's end, bsdthread_terminate(2).  The addresses and the flags
 * below are those of that file.
 */

#include "dtv_pthread.h"

/* PTHREAD_START_CUSTOM: the stack is the caller's; the kernel maps none. */
#define PTHREAD_START_CUSTOM 0x01000000

extern void dtv_pthread_start(void) __asm("_dtv_pthread_start");

/* 0: not done; 1: done; -1: the kernel refused (error in dtv_err). */
static int registration;

/* The size libpthread gives the kernel is that of its struct pthread; this is
 * the part of the descriptor that is not the stack. */
#define THREAD_HEADER (sizeof(struct dtv_thread) - DTV_THREAD_STACK)

void
dtv_pthread_body(struct dtv_thread *thread, long port, void *(*fun)(void *), void *arg)
{
	void *result = fun(arg);

	thread->result = result;
	__sync_synchronize();
	thread->done = 1;
	__sync_synchronize();

	/*
	 * No stack is given back (the descriptor is static storage) and no
	 * semaphore is signalled; the port the kernel made for this thread is
	 * released.  The kernel ends the thread here: nothing below runs.
	 */
	scall(SYS_BSDTHREAD_TERMINATE, 0, 0, port, 0, 0, 0);
	dtv_printf("dtv-pthread: bsdthread_terminate came back, errno %ld\n", dtv_err);
	dtv_exit(1);
}

int
dtv_pthread_create(struct dtv_thread *thread, void *(*fun)(void *), void *arg)
{
	long answer;

	if (registration == 0) {
		/*
		 * Once per process: where a thread starts, where a workqueue
		 * thread starts (there is none here: the kernel is given the same
		 * address, which it records and does not call), and the size.  No
		 * table of initialisation, so no thread-local storage offset.
		 */
		answer = scall7(SYS_BSDTHREAD_REGISTER, (long)dtv_pthread_start,
		    (long)dtv_pthread_start, (long)THREAD_HEADER, 0, 0, 0, 0);
		registration = answer < 0 ? -1 : 1;
		if (answer < 0) {
			dtv_printf("dtv-pthread: bsdthread_register failed, errno %ld\n", dtv_err);
			return -1;
		}
		dtv_printf("dtv-pthread: registered; the kernel answers 0x%lx\n", answer);
	}

	thread->fun = fun;
	thread->arg = arg;
	thread->result = NULL;
	thread->done = 0;

	/* The thread starts with sp at the top of its stack. */
	answer = scall(SYS_BSDTHREAD_CREATE, (long)fun, (long)arg,
	    (long)thread->stack + sizeof(thread->stack), (long)thread,
	    PTHREAD_START_CUSTOM, 0);
	if (answer < 0) {
		dtv_printf("dtv-pthread: bsdthread_create failed, errno %ld\n", dtv_err);
		return -1;
	}
	return 0;
}

void *
dtv_pthread_join(struct dtv_thread *thread, void **result)
{
	/*
	 * The word the thread sets before it ends itself.  Nothing is freed
	 * here, so the thread may still be running its last system call when
	 * this answers: its result is not.
	 */
	while (thread->done == 0) {
		dtv_sleep(1);
	}
	__sync_synchronize();
	if (result != NULL) {
		*result = thread->result;
	}
	return thread->result;
}
