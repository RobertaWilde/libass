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

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ass_font_fallback.h"
#include "ass_utils.h"

#if defined(_WIN32) && !defined(__CYGWIN__)
#include <windows.h>
#elif defined(__GNUC__) || defined(__clang__)
static __thread char ass_fallback_thread_token;
#else
#include <pthread.h>
#endif

#define FALLBACK_BUCKET_MIN 64
#define FALLBACK_BUCKET_MAX 4096
#define FALLBACK_REJECT_ENTRIES ASS_FONT_FALLBACK_REJECT_ENTRIES

typedef struct fallback_entry {
    struct fallback_entry *hash_next;
    struct fallback_entry *lru_prev, *lru_next;
    uint64_t hash;
    char *family;
    size_t family_len;
    unsigned bold;
    unsigned italic;
    uint32_t codepoint;
    ASS_FontSelectStatus status;
    ASS_FontFallbackCandidate candidate;
    size_t bytes;
} FallbackEntry;

typedef struct {
    uint64_t tag;
    int uid;
    uint32_t codepoint;
} RejectEntry;

struct ass_font_fallback_cache {
#if defined(_WIN32) && !defined(__CYGWIN__)
    CRITICAL_SECTION lock;
#elif defined(__GNUC__) || defined(__clang__)
    volatile uintptr_t lock_owner;
    unsigned lock_depth;
#else
    pthread_mutex_t lock;
#endif

    size_t max_entries;
    size_t max_bytes;
    size_t entries;
    size_t bytes;
    size_t buckets_count;
    FallbackEntry **buckets;
    FallbackEntry *lru_first, *lru_last;

    RejectEntry rejects[FALLBACK_REJECT_ENTRIES];
    size_t reject_count;

    size_t fixed_bytes;
};

static uint64_t mix64(uint64_t x)
{
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static uint64_t fallback_key_hash(const ASS_FontFallbackKey *key,
                                  size_t family_len)
{
    uint64_t hash = mix64(key->codepoint);
    hash = mix64(hash ^ key->bold);
    hash = mix64(hash ^ key->italic);
    hash = mix64(hash ^ family_len);
    for (size_t i = 0; i < family_len; i++)
        hash = (hash ^ key->family[i]) * UINT64_C(0x100000001b3);
    hash = mix64(hash);
    return hash;
}

static uint64_t reject_key_hash(int uid, uint32_t codepoint)
{
    return mix64(((uint64_t) (uint32_t) uid << 32) ^ codepoint) | 1;
}

static void fallback_lock_init(ASS_FontFallbackCache *cache)
{
#if defined(_WIN32) && !defined(__CYGWIN__)
    InitializeCriticalSection(&cache->lock);
#elif defined(__GNUC__) || defined(__clang__)
    cache->lock_owner = 0;
    cache->lock_depth = 0;
#else
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&cache->lock, &attr);
    pthread_mutexattr_destroy(&attr);
#endif
}

static void fallback_lock_done(ASS_FontFallbackCache *cache)
{
#if defined(_WIN32) && !defined(__CYGWIN__)
    DeleteCriticalSection(&cache->lock);
#elif !defined(__GNUC__) && !defined(__clang__)
    pthread_mutex_destroy(&cache->lock);
#else
    (void) cache;
#endif
}

void ass_font_fallback_lock(ASS_FontFallbackCache *cache)
{
    if (!cache)
        return;
#if defined(_WIN32) && !defined(__CYGWIN__)
    EnterCriticalSection(&cache->lock);
#elif defined(__GNUC__) || defined(__clang__)
    uintptr_t self = (uintptr_t) &ass_fallback_thread_token;
    unsigned spins = 0;
    for (;;) {
        uintptr_t expected = 0;
        if (__atomic_compare_exchange_n(&cache->lock_owner, &expected, self,
                                        false, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED)) {
            cache->lock_depth = 1;
            return;
        }
        if (expected == self) {
            cache->lock_depth++;
            return;
        }
        if (++spins < 256)
            continue;
        spins = 0;
#if defined(__x86_64__) || defined(__i386__)
        __asm__ __volatile__("pause");
#else
        /* Let the compiler emit a branch; this is only a contention path. */
#endif
    }
#else
    pthread_mutex_lock(&cache->lock);
#endif
}

void ass_font_fallback_unlock(ASS_FontFallbackCache *cache)
{
    if (!cache)
        return;
#if defined(_WIN32) && !defined(__CYGWIN__)
    LeaveCriticalSection(&cache->lock);
#elif defined(__GNUC__) || defined(__clang__)
    if (cache->lock_depth > 1) {
        cache->lock_depth--;
        return;
    }
    cache->lock_depth = 0;
    __atomic_store_n(&cache->lock_owner, 0, __ATOMIC_RELEASE);
#else
    pthread_mutex_unlock(&cache->lock);
#endif
}

static size_t next_pow2(size_t value)
{
    size_t result = FALLBACK_BUCKET_MIN;
    while (result < value && result < FALLBACK_BUCKET_MAX)
        result <<= 1;
    return result;
}

ASS_FontFallbackCache *ass_font_fallback_cache_new(size_t max_entries,
                                                   size_t max_bytes)
{
    if (!max_entries)
        max_entries = ASS_FONT_FALLBACK_DEFAULT_ENTRIES;
    if (!max_bytes)
        max_bytes = ASS_FONT_FALLBACK_DEFAULT_BYTES;

    ASS_FontFallbackCache *cache = calloc(1, sizeof(*cache));
    if (!cache)
        return NULL;

    cache->max_entries = max_entries;
    cache->max_bytes = max_bytes;
    size_t wanted_buckets = max_entries > SIZE_MAX / 2 ?
        SIZE_MAX : max_entries * 2;
    cache->buckets_count = next_pow2(wanted_buckets);
    cache->buckets = calloc(cache->buckets_count, sizeof(*cache->buckets));
    if (!cache->buckets) {
        free(cache);
        return NULL;
    }

    cache->fixed_bytes = sizeof(*cache) +
        cache->buckets_count * sizeof(*cache->buckets);
    if (cache->fixed_bytes > cache->max_bytes) {
        free(cache->buckets);
        free(cache);
        return NULL;
    }

    fallback_lock_init(cache);
    return cache;
}

void ass_font_fallback_candidate_done(ASS_FontFallbackCandidate *candidate)
{
    if (!candidate)
        return;
    free(candidate->path);
    free(candidate->postscript_name);
    memset(candidate, 0, sizeof(*candidate));
}

static size_t candidate_bytes(const ASS_FontFallbackCandidate *candidate)
{
    if (!candidate)
        return 0;
    size_t bytes = 0;
    if (candidate->path)
        bytes += strlen(candidate->path) + 1;
    if (candidate->postscript_name)
        bytes += strlen(candidate->postscript_name) + 1;
    return bytes;
}

static bool copy_candidate(ASS_FontFallbackCandidate *dst,
                           const ASS_FontFallbackCandidate *src)
{
    memset(dst, 0, sizeof(*dst));
    if (!src)
        return true;
    *dst = *src;
    dst->path = src->path ? strdup(src->path) : NULL;
    dst->postscript_name = src->postscript_name ?
        strdup(src->postscript_name) : NULL;
    if ((src->path && !dst->path) ||
        (src->postscript_name && !dst->postscript_name)) {
        ass_font_fallback_candidate_done(dst);
        return false;
    }
    return true;
}

static void entry_free(FallbackEntry *entry)
{
    free(entry->family);
    ass_font_fallback_candidate_done(&entry->candidate);
    free(entry);
}

static void entry_unlink(ASS_FontFallbackCache *cache, FallbackEntry *entry)
{
    size_t bucket = entry->hash & (cache->buckets_count - 1);
    FallbackEntry **link = &cache->buckets[bucket];
    while (*link && *link != entry)
        link = &(*link)->hash_next;
    if (*link)
        *link = entry->hash_next;

    if (entry->lru_prev)
        entry->lru_prev->lru_next = entry->lru_next;
    else
        cache->lru_first = entry->lru_next;
    if (entry->lru_next)
        entry->lru_next->lru_prev = entry->lru_prev;
    else
        cache->lru_last = entry->lru_prev;

    cache->entries--;
    cache->bytes -= entry->bytes;
}

static void entry_remove(ASS_FontFallbackCache *cache, FallbackEntry *entry)
{
    entry_unlink(cache, entry);
    entry_free(entry);
}

static void lru_append(ASS_FontFallbackCache *cache, FallbackEntry *entry)
{
    entry->lru_next = NULL;
    entry->lru_prev = cache->lru_last;
    if (cache->lru_last)
        cache->lru_last->lru_next = entry;
    else
        cache->lru_first = entry;
    cache->lru_last = entry;
}

static void lru_touch(ASS_FontFallbackCache *cache, FallbackEntry *entry)
{
    if (entry == cache->lru_last)
        return;
    if (entry->lru_prev)
        entry->lru_prev->lru_next = entry->lru_next;
    else
        cache->lru_first = entry->lru_next;
    entry->lru_next->lru_prev = entry->lru_prev;
    entry->lru_next = NULL;
    entry->lru_prev = cache->lru_last;
    cache->lru_last->lru_next = entry;
    cache->lru_last = entry;
}

static FallbackEntry *entry_find(ASS_FontFallbackCache *cache,
                                 const ASS_FontFallbackKey *key,
                                 size_t family_len, uint64_t hash)
{
    size_t bucket = hash & (cache->buckets_count - 1);
    for (FallbackEntry *entry = cache->buckets[bucket]; entry;
         entry = entry->hash_next) {
        if (entry->hash == hash && entry->family_len == family_len &&
            entry->bold == key->bold && entry->italic == key->italic &&
            entry->codepoint == key->codepoint &&
            !memcmp(entry->family, key->family, family_len))
            return entry;
    }
    return NULL;
}

void ass_font_fallback_clear(ASS_FontFallbackCache *cache)
{
    if (!cache)
        return;
    ass_font_fallback_lock(cache);
    FallbackEntry *entry = cache->lru_first;
    while (entry) {
        FallbackEntry *next = entry->lru_next;
        entry_free(entry);
        entry = next;
    }
    memset(cache->buckets, 0,
           cache->buckets_count * sizeof(*cache->buckets));
    cache->lru_first = cache->lru_last = NULL;
    cache->entries = 0;
    cache->bytes = 0;
    memset(cache->rejects, 0, sizeof(cache->rejects));
    cache->reject_count = 0;
    ass_font_fallback_unlock(cache);
}

void ass_font_fallback_cache_free(ASS_FontFallbackCache *cache)
{
    if (!cache)
        return;
    ass_font_fallback_clear(cache);
    fallback_lock_done(cache);
    free(cache->buckets);
    free(cache);
}

bool ass_font_fallback_get(ASS_FontFallbackCache *cache,
                           const ASS_FontFallbackKey *key,
                           ASS_FontSelectStatus *status,
                           ASS_FontFallbackCandidate *out)
{
    if (out)
        memset(out, 0, sizeof(*out));
    if (!cache || !key || !key->family)
        return false;

    size_t family_len = strlen(key->family);
    uint64_t hash = fallback_key_hash(key, family_len);
    bool found = false;

    ass_font_fallback_lock(cache);
    FallbackEntry *entry = entry_find(cache, key, family_len, hash);
    if (entry) {
        lru_touch(cache, entry);
        if (status)
            *status = entry->status;
        if (entry->status == ASS_FONT_SELECT_OK && out) {
            if (copy_candidate(out, &entry->candidate))
                found = true;
        } else {
            found = true;
        }
    }
    ass_font_fallback_unlock(cache);
    return found;
}

static bool entry_fits(ASS_FontFallbackCache *cache, size_t bytes)
{
    return cache->entries < cache->max_entries &&
        bytes <= cache->max_bytes - cache->fixed_bytes - cache->bytes;
}

void ass_font_fallback_put(ASS_FontFallbackCache *cache,
                           const ASS_FontFallbackKey *key,
                           ASS_FontSelectStatus status,
                           const ASS_FontFallbackCandidate *candidate)
{
    if (!cache || !key || !key->family)
        return;

    size_t family_len = strlen(key->family);
    uint64_t hash = fallback_key_hash(key, family_len);
    size_t strings = family_len + 1 + candidate_bytes(candidate);
    size_t needed = sizeof(FallbackEntry) + strings;

    if (needed > cache->max_bytes - cache->fixed_bytes)
        return;

    FallbackEntry *entry = calloc(1, sizeof(*entry));
    char *family = strdup(key->family);
    if (!entry || !family) {
        free(entry);
        free(family);
        return;
    }
    if (!copy_candidate(&entry->candidate,
                        status == ASS_FONT_SELECT_OK ? candidate : NULL)) {
        free(family);
        free(entry);
        return;
    }

    entry->family = family;
    entry->family_len = family_len;
    entry->bold = key->bold;
    entry->italic = key->italic;
    entry->codepoint = key->codepoint;
    entry->hash = hash;
    entry->status = status;
    entry->bytes = needed;

    ass_font_fallback_lock(cache);
    FallbackEntry *old = entry_find(cache, key, family_len, hash);
    if (old)
        entry_remove(cache, old);

    while (!entry_fits(cache, needed) && cache->lru_first)
        entry_remove(cache, cache->lru_first);

    if (!entry_fits(cache, needed)) {
        ass_font_fallback_unlock(cache);
        entry_free(entry);
        return;
    }

    size_t bucket = hash & (cache->buckets_count - 1);
    entry->hash_next = cache->buckets[bucket];
    cache->buckets[bucket] = entry;
    lru_append(cache, entry);
    cache->entries++;
    cache->bytes += needed;
    ass_font_fallback_unlock(cache);
}

bool ass_font_fallback_is_rejected(ASS_FontFallbackCache *cache,
                                   int uid, uint32_t codepoint)
{
    if (!cache)
        return false;
    uint64_t hash = reject_key_hash(uid, codepoint);
    size_t slot = hash & (FALLBACK_REJECT_ENTRIES - 1);
    bool found = false;
    ass_font_fallback_lock(cache);
    RejectEntry *entry = &cache->rejects[slot];
    if (entry->tag == hash && entry->uid == uid &&
        entry->codepoint == codepoint)
        found = true;
    ass_font_fallback_unlock(cache);
    return found;
}

void ass_font_fallback_reject(ASS_FontFallbackCache *cache,
                              int uid, uint32_t codepoint)
{
    if (!cache)
        return;
    uint64_t hash = reject_key_hash(uid, codepoint);
    size_t slot = hash & (FALLBACK_REJECT_ENTRIES - 1);
    ass_font_fallback_lock(cache);
    RejectEntry *entry = &cache->rejects[slot];
    if (!entry->tag)
        cache->reject_count++;
    entry->tag = hash;
    entry->uid = uid;
    entry->codepoint = codepoint;
    ass_font_fallback_unlock(cache);
}

size_t ass_font_fallback_cache_entries(ASS_FontFallbackCache *cache)
{
    if (!cache)
        return 0;
    ass_font_fallback_lock(cache);
    size_t result = cache->entries;
    ass_font_fallback_unlock(cache);
    return result;
}

size_t ass_font_fallback_cache_bytes(ASS_FontFallbackCache *cache)
{
    if (!cache)
        return 0;
    ass_font_fallback_lock(cache);
    size_t result = cache->fixed_bytes + cache->bytes;
    ass_font_fallback_unlock(cache);
    return result;
}

size_t ass_font_fallback_reject_count(ASS_FontFallbackCache *cache)
{
    if (!cache)
        return 0;
    ass_font_fallback_lock(cache);
    size_t result = cache->reject_count;
    ass_font_fallback_unlock(cache);
    return result;
}

ASS_FontSelectStatus ass_font_fallback_check_text(size_t bytes,
                                                   size_t codepoints)
{
    if (bytes > ASS_FONT_FALLBACK_TEXT_BYTES ||
        codepoints > ASS_FONT_FALLBACK_TEXT_CODEPOINTS)
        return ASS_FONT_SELECT_TEXT_TOO_LONG;
    return ASS_FONT_SELECT_OK;
}
