/*
 * Mixed-workload lock test: many threads alternate between the two roles
 * a real player uses concurrently -- frame production and renderer
 * reconfiguration -- against the same ASS_Mutex.  The invariant is that the
 * guarded configuration block can never observe a torn update.
 */

#include "config.h"
#include "ass_compat.h"

#include <pthread.h>
#include <stdio.h>
#include <stdint.h>

#include "ass_mutex.h"

#define THREADS 12
#define ROUNDS 50000

static ASS_Mutex lock;

// Paired fields that must always change together under the lock.
static int frame_width;
static int frame_height;
static long long observed_inconsistent;

struct role {
    int producer;
    unsigned seed;
};

static unsigned next_rand(unsigned *seed)
{
    *seed = *seed * 1103515245u + 12345u;
    return *seed;
}

static void *worker(void *opaque)
{
    struct role *role = opaque;
    for (int r = 0; r < ROUNDS; r++) {
        ass_mutex_lock(&lock);
        if (role->producer) {
            // Reader: the pair must always be internally consistent.
            if (frame_width * 2 != frame_height)
                __atomic_add_fetch(&observed_inconsistent, 1,
                                   __ATOMIC_RELAXED);
        } else {
            // Writer: update both fields as one atomic configuration step.
            int w = 640 + (next_rand(&role->seed) % 20) * 80;
            frame_width = w;
            frame_height = w * 2;
        }
        ass_mutex_unlock(&lock);
    }
    return NULL;
}

int main(void)
{
    if (!ass_mutex_init(&lock)) {
        fprintf(stderr, "mutex init failed\n");
        return 2;
    }

    frame_width = 640;
    frame_height = 1280;

    pthread_t threads[THREADS];
    struct role roles[THREADS];
    for (int i = 0; i < THREADS; i++) {
        roles[i].producer = (i & 1);
        roles[i].seed = (unsigned) (i + 1);
        if (pthread_create(&threads[i], NULL, worker, &roles[i]))
            return 2;
    }
    for (int i = 0; i < THREADS; i++)
        pthread_join(threads[i], NULL);

    ass_mutex_destroy(&lock);

    if (observed_inconsistent) {
        printf("FAIL: %lld torn configuration reads\n",
               observed_inconsistent);
        return 1;
    }
    printf("PASS: mixed render/configure workload stays consistent\n");
    return 0;
}
