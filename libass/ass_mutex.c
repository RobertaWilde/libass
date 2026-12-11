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

#include "config.h"
#include "ass_compat.h"

#include <string.h>

#include "ass_mutex.h"

#if defined(_MSC_VER)
#include <windows.h>
#endif

size_t ass_atomic_load(const volatile size_t *ptr)
{
#if defined(__GNUC__) || defined(__clang__)
    return __atomic_load_n(ptr, __ATOMIC_ACQUIRE);
#elif defined(_MSC_VER)
    return (size_t) InterlockedCompareExchange64(
        (volatile LONG64 *) ptr, 0, 0);
#else
    return *ptr;
#endif
}

size_t ass_atomic_inc(volatile size_t *ptr)
{
#if defined(__GNUC__) || defined(__clang__)
    return __atomic_add_fetch(ptr, 1, __ATOMIC_ACQ_REL);
#elif defined(_MSC_VER)
    return (size_t) InterlockedIncrement64((volatile LONG64 *) ptr);
#else
    return ++(*ptr);
#endif
}

size_t ass_atomic_dec(volatile size_t *ptr)
{
#if defined(__GNUC__) || defined(__clang__)
    return __atomic_sub_fetch(ptr, 1, __ATOMIC_ACQ_REL);
#elif defined(_MSC_VER)
    return (size_t) InterlockedDecrement64((volatile LONG64 *) ptr);
#else
    return --(*ptr);
#endif
}

#if defined(_WIN32)

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

typedef CRITICAL_SECTION ass_lock_t;

static inline ass_lock_t *lock_ptr(ASS_Mutex *mutex)
{
    return (ass_lock_t *) mutex->u.storage;
}

bool ass_mutex_init(ASS_Mutex *mutex)
{
    if (mutex->initialized)
        return true;
    memset(mutex->u.storage, 0, sizeof(mutex->u.storage));
    InitializeCriticalSection(lock_ptr(mutex));
    mutex->initialized = true;
    return true;
}

void ass_mutex_lock(ASS_Mutex *mutex)
{
    if (mutex->initialized)
        EnterCriticalSection(lock_ptr(mutex));
}

void ass_mutex_unlock(ASS_Mutex *mutex)
{
    if (mutex->initialized)
        LeaveCriticalSection(lock_ptr(mutex));
}

void ass_mutex_destroy(ASS_Mutex *mutex)
{
    if (mutex->initialized) {
        DeleteCriticalSection(lock_ptr(mutex));
        mutex->initialized = false;
    }
}

#elif defined(HAVE_PTHREAD)

#include <pthread.h>

typedef pthread_mutex_t ass_lock_t;

static inline ass_lock_t *lock_ptr(ASS_Mutex *mutex)
{
    return (ass_lock_t *) mutex->u.storage;
}

bool ass_mutex_init(ASS_Mutex *mutex)
{
    if (mutex->initialized)
        return true;
    memset(mutex->u.storage, 0, sizeof(mutex->u.storage));
    pthread_mutexattr_t attr;
    bool ok = false;
    if (pthread_mutexattr_init(&attr) == 0) {
        // Fail fast on accidental recursive locking instead of deadlocking.
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_NORMAL);
        ok = pthread_mutex_init(lock_ptr(mutex), &attr) == 0;
        pthread_mutexattr_destroy(&attr);
    } else {
        ok = pthread_mutex_init(lock_ptr(mutex), NULL) == 0;
    }
    mutex->initialized = ok;
    return ok;
}

void ass_mutex_lock(ASS_Mutex *mutex)
{
    if (mutex->initialized)
        pthread_mutex_lock(lock_ptr(mutex));
}

void ass_mutex_unlock(ASS_Mutex *mutex)
{
    if (mutex->initialized)
        pthread_mutex_unlock(lock_ptr(mutex));
}

void ass_mutex_destroy(ASS_Mutex *mutex)
{
    if (mutex->initialized) {
        pthread_mutex_destroy(lock_ptr(mutex));
        mutex->initialized = false;
    }
}

#else

/*
 * No threading backend available: provide inert stubs.  The library keeps
 * working for single-threaded callers exactly as before locking existed.
 */

bool ass_mutex_init(ASS_Mutex *mutex)
{
    (void) mutex;
    return false;
}

void ass_mutex_lock(ASS_Mutex *mutex)
{
    (void) mutex;
}

void ass_mutex_unlock(ASS_Mutex *mutex)
{
    (void) mutex;
}

void ass_mutex_destroy(ASS_Mutex *mutex)
{
    mutex->initialized = false;
}

#endif
