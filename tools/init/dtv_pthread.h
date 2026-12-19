/*
 * dtv_pthread.h: a thread made the way pthread_create(3) makes one, for a program
 * that has no libpthread.
 *
 * Apple's libpthread makes a thread with two system calls: bsdthread_register()
 * gives the kernel the address of the routine a new thread starts in, once per
 * process, and bsdthread_create() makes the thread and starts it there.  Both are
 * in the kernel image (the kernel half of libpthread, patch 0022 of the series,
 * kern/kern_support.c of libpthread-514.100.2).  This does what they do, with
 * none of the rest of libpthread: a descriptor and a stack in static storage,
 * and a join that waits for a word the thread sets before it ends itself.
 *
 * The thread starts in dtv_pthread_start (dtv_pthread.S), with the kernel's
 * arguments (the descriptor, the port of the thread, the function and its
 * argument), calls the function, keeps what it returns and ends itself with
 * bsdthread_terminate(2), as libpthread's thread does.
 */

#ifndef _DTV_PTHREAD_H_
#define _DTV_PTHREAD_H_

#include "dtv.h"

#define DTV_THREAD_STACK 65536

struct dtv_thread {
	void *(*fun)(void *);
	void *arg;
	void *result;
	volatile long done;
	unsigned char stack[DTV_THREAD_STACK] __attribute__((aligned(16)));
};

/* dtv_pthread_create THREAD FUN ARG: 0, or the error and -1.  At most
 * DTV_THREAD_STACK bytes of stack, in the descriptor. */
int dtv_pthread_create(struct dtv_thread *thread, void *(*fun)(void *), void *arg);

/* dtv_pthread_join THREAD RESULT: waits for the thread and answers what its
 * function returned (also in *RESULT when RESULT is not NULL), or NULL. */
void *dtv_pthread_join(struct dtv_thread *thread, void **result);

#endif /* _DTV_PTHREAD_H_ */
