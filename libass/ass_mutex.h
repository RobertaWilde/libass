/*
 * Copyright (C) 2026 libass contributors
 *
 * This file is part of libass.
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#ifndef LIBASS_MUTEX_H
#define LIBASS_MUTEX_H

#include <stdbool.h>
#include <stddef.h>

/*
 * Small, self-contained mutual-exclusion wrapper used to make a single
 * ASS_Renderer safe against concurrent use from multiple threads.
 *
 * The storage is deliberately kept as a plain byte array so that this
 * header does not have to pull in pthread.h or windows.h: every public
 * structure embeds the wrapper by value and the real lock object is
 * placement-constructed inside the storage on first use.
 */

#if defined(_WIN32)
// RTL_CRITICAL_SECTION holds six pointer-sized fields; reserve room for
// eight pointers to stay safe across 32- and 64-bit ABIs without pulling
// windows.h into this header.
#define ASS_MUTEX_STORAGE (8 * sizeof(void *))
#elif defined(HAVE_PTHREAD)
#include <pthread.h>
#define ASS_MUTEX_STORAGE sizeof(pthread_mutex_t)
#else
#define ASS_MUTEX_STORAGE sizeof(void *)
#endif

typedef struct ass_mutex {
    union ass_mutex_storage {
        void *align_ptr;
        long long align_ll;
        unsigned char storage[ASS_MUTEX_STORAGE];
    } u;
    bool initialized;
} ASS_Mutex;

/*
 * Lazily initialize the lock.  Returns true on success.  A failed call
 * leaves the mutex in an unlocked, inert state instead of half-initialized
 * storage, so callers can keep working single-threaded.
 */
bool ass_mutex_init(ASS_Mutex *mutex);

/* Lock/unlock are no-ops when initialization failed or is unsupported. */
void ass_mutex_lock(ASS_Mutex *mutex);
void ass_mutex_unlock(ASS_Mutex *mutex);

/* Destroy is idempotent and safe on an never-initialized mutex. */
void ass_mutex_destroy(ASS_Mutex *mutex);

/*
 * Atomic reference counting for image lists that may outlive a single
 * ass_render_frame() call and be released from a different thread.
 */
size_t ass_atomic_load(const volatile size_t *ptr);
size_t ass_atomic_inc(volatile size_t *ptr);
size_t ass_atomic_dec(volatile size_t *ptr);

#endif /* LIBASS_MUTEX_H */
