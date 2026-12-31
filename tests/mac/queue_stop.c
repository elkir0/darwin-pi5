/* SPDX-License-Identifier: MIT */
/* An ordinary program whose queues can stop for ever on macOS 27.
 *
 * Nine groups that have nothing to do with one another. In each, two serial queues stand on a third one, as
 * many applications do, and five threads of five priorities put small blocks on the two, some with
 * dispatch_async(), the others with dispatch_sync(). These are public functions, and no block waits for another
 * one, so a group has no reason to stop. A group that has run nothing for the last ten seconds, with five
 * threads that wait for it, has stopped for ever.
 *
 *   clang -O2 -arch arm64 -o queue_stop queue_stop.c && ./queue_stop
 *
 * Argument: seconds (60). The stop is a race of a few microseconds, so it is a matter of luck;
 * ../guest/lost_request_guest.c shows the cause each time. */
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

enum { GROUPS = 9, THREADS = 5, STOPPED_AFTER = 10 };

static struct group {
    dispatch_queue_t queues[2];
    _Atomic long blocks; /* how many it has run */
    char apart[104];     /* each group in memory of its own */
} groups[GROUPS];

static void block(void *context) {
    ((struct group *)context)->blocks++;
}

/* As a block that reads a file would: now and then it sleeps a little. */
static void block_that_sleeps(void *context) {
    if (((struct group *)context)->blocks++ % 16 == 0) usleep(20);
}

static void *worker(void *argument) {
    static const qos_class_t priorities[THREADS] = {QOS_CLASS_USER_INTERACTIVE, QOS_CLASS_USER_INITIATED,
                                                    QOS_CLASS_DEFAULT, QOS_CLASS_UTILITY, QOS_CLASS_BACKGROUND};
    long number = (long)argument;
    struct group *group = &groups[number / THREADS];
    unsigned seed = (unsigned)number * 7919u + 1;
    pthread_set_qos_class_self_np(priorities[number % THREADS], 0);
    for (;;) {
        if (rand_r(&seed) % 100 < 30)
            dispatch_async_f(group->queues[rand_r(&seed) & 1], group, block_that_sleeps);
        dispatch_sync_f(group->queues[rand_r(&seed) & 1], group, block);
        for (volatile int pause = rand_r(&seed) % 300; pause > 0; pause--) {
        }
    }
    return NULL;
}

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 60, still[GROUPS] = {0}, stopped = 0;
    long before[GROUPS] = {0}, all = 0;
    if (seconds <= STOPPED_AFTER) {
        fprintf(stderr, "queue_stop: more than %d seconds, please\n", STOPPED_AFTER);
        return 2;
    }
    for (int i = 0; i < GROUPS; i++) {
        dispatch_queue_t third = dispatch_queue_create("third", DISPATCH_QUEUE_SERIAL);
        for (int j = 0; j < 2; j++)
            groups[i].queues[j] = dispatch_queue_create_with_target("one of two", DISPATCH_QUEUE_SERIAL, third);
    }
    for (long i = 0; i < GROUPS * THREADS; i++) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, worker, (void *)i) != 0) return 2;
    }
    for (int second = 0; second < seconds; second++) {
        sleep(1);
        for (int i = 0; i < GROUPS; i++) {
            still[i] = groups[i].blocks == before[i] ? still[i] + 1 : 0;
            before[i] = groups[i].blocks;
        }
    }
    for (int i = 0; i < GROUPS; i++) {
        all += before[i];
        if (still[i] >= STOPPED_AFTER) {
            stopped++;
            printf("group %d: nothing for %d seconds, after %ld blocks\n", i + 1, still[i], before[i]);
        }
    }
    printf("queue_stop: %d of %d groups STOPPED FOR EVER, %ld blocks in %d s\n", stopped, GROUPS, all, seconds);
    fflush(stdout);
    _exit(stopped != 0); /* the threads that wait will never come back */
}
