/*
 * Self-contained stress test for the renderer lock and the atomic
 * reference-counting helpers.  Unlike test.c it does not link against
 * FreeType/HarfBuzz, so it can be built and run on minimal systems to
 * validate the concurrency guarantees required for multi-threaded
 * rendering.
 */

#include "config.h"
#include "ass_compat.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ass_mutex.h"

#define THREADS 8
#define ITERATIONS 200000

static ASS_Mutex lock;
static volatile size_t guarded_counter;
static volatile size_t ref_count;

struct worker_arg {
    int id;
    size_t local_sum;
};

static void *lock_worker(void *opaque)
{
    struct worker_arg *arg = opaque;
    for (int i = 0; i < ITERATIONS; i++) {
        ass_mutex_lock(&lock);
        size_t snapshot = guarded_counter;
        guarded_counter = snapshot + 1;
        // A second read inside the critical section must observe our write.
        if (guarded_counter != snapshot + 1) {
            ass_mutex_unlock(&lock);
            return (void *) 1;
        }
        ass_mutex_unlock(&lock);
        arg->local_sum++;
    }
    return NULL;
}

static void *refcount_worker(void *opaque)
{
    (void) opaque;
    for (int i = 0; i < ITERATIONS; i++) {
        // Alternate increments and decrements while keeping the counter
        // positive: a high water mark is added first so the value can
        // never legitimately reach zero during the run.
        if (i & 1)
            ass_atomic_dec(&ref_count);
        else
            ass_atomic_inc(&ref_count);
    }
    return NULL;
}

int main(void)
{
    int failures = 0;

    if (!ass_mutex_init(&lock)) {
        fprintf(stderr, "mutex initialization failed\n");
        return 2;
    }

    pthread_t threads[THREADS];
    struct worker_arg args[THREADS];
    memset(args, 0, sizeof(args));

    for (int i = 0; i < THREADS; i++) {
        args[i].id = i;
        if (pthread_create(&threads[i], NULL, lock_worker, &args[i])) {
            fprintf(stderr, "pthread_create failed\n");
            return 2;
        }
    }
    for (int i = 0; i < THREADS; i++) {
        void *result = NULL;
        pthread_join(threads[i], &result);
        if (result)
            failures++;
    }

    size_t expected = (size_t) THREADS * ITERATIONS;
    if (guarded_counter != expected) {
        fprintf(stderr, "lost updates: got %zu, expected %zu\n",
                guarded_counter, expected);
        failures++;
    }

    // Reference count stress: every worker holds one reservation and
    // performs an equal number of increments and decrements, so after all
    // reservations are released the counter must be exactly zero.
    ref_count = THREADS;
    pthread_t rc_threads[THREADS];
    for (int i = 0; i < THREADS; i++) {
        if (pthread_create(&rc_threads[i], NULL, refcount_worker, NULL)) {
            fprintf(stderr, "pthread_create failed\n");
            return 2;
        }
    }
    for (int i = 0; i < THREADS; i++) {
        void *result = NULL;
        pthread_join(rc_threads[i], &result);
        if (result)
            failures++;
        ass_atomic_dec(&ref_count);
    }
    if (ass_atomic_load(&ref_count) != 0) {
        fprintf(stderr, "refcount leaked: %zu\n",
                ass_atomic_load(&ref_count));
        failures++;
    }

    ass_mutex_destroy(&lock);

    if (failures) {
        printf("FAIL: %d concurrency check(s) failed\n", failures);
        return 1;
    }
    printf("PASS: mutex mutual exclusion and atomic refcounts\n");
    return 0;
}
