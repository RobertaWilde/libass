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

#ifndef LIBASS_FONT_FALLBACK_H
#define LIBASS_FONT_FALLBACK_H

#include <stddef.h>
#include <stdint.h>

#include "ass_fontselect.h"

/*
 * Resource limits for the fallback component. These are hard limits: neither
 * successful selection entries nor rejected candidate entries may grow past
 * their configured bounds. The defaults are intentionally generous enough
 * for full multilingual subtitle tracks while still bounding memory use.
 */
#define ASS_FONT_FALLBACK_DEFAULT_ENTRIES 512
#define ASS_FONT_FALLBACK_DEFAULT_BYTES (256 * 1024)
#define ASS_FONT_FALLBACK_REJECT_ENTRIES 2048
#define ASS_FONT_FALLBACK_TEXT_CODEPOINTS (1 << 16)
#define ASS_FONT_FALLBACK_TEXT_BYTES (1024 * 1024)

typedef struct {
    int uid;
    int index;
    char *path;             /* owned */
    char *postscript_name;  /* owned */
    ASS_FontStream stream;
} ASS_FontFallbackCandidate;

typedef struct {
    const char *family;
    unsigned bold;
    unsigned italic;
    uint32_t codepoint;
} ASS_FontFallbackKey;

ASS_FontFallbackCache *ass_font_fallback_cache_new(size_t max_entries,
                                                   size_t max_bytes);
void ass_font_fallback_cache_free(ASS_FontFallbackCache *cache);

/*
 * The lock also protects the font selector database for callers that share a
 * selector between render threads. It is recursive because provider callbacks
 * may add fonts while a selection is in progress.
 */
void ass_font_fallback_lock(ASS_FontFallbackCache *cache);
void ass_font_fallback_unlock(ASS_FontFallbackCache *cache);

/*
 * Successful selection lookup deep-copies the candidate; release it with
 * ass_font_fallback_candidate_done.
 * Returns true when the key is cached. A cached failure has no candidate.
 */
bool ass_font_fallback_get(ASS_FontFallbackCache *cache,
                           const ASS_FontFallbackKey *key,
                           ASS_FontSelectStatus *status,
                           ASS_FontFallbackCandidate *out);
void ass_font_fallback_put(ASS_FontFallbackCache *cache,
                           const ASS_FontFallbackKey *key,
                           ASS_FontSelectStatus status,
                           const ASS_FontFallbackCandidate *candidate);
void ass_font_fallback_candidate_done(ASS_FontFallbackCandidate *candidate);

bool ass_font_fallback_is_rejected(ASS_FontFallbackCache *cache,
                                   int uid, uint32_t codepoint);
void ass_font_fallback_reject(ASS_FontFallbackCache *cache,
                              int uid, uint32_t codepoint);
void ass_font_fallback_clear(ASS_FontFallbackCache *cache);

size_t ass_font_fallback_cache_entries(ASS_FontFallbackCache *cache);
size_t ass_font_fallback_cache_bytes(ASS_FontFallbackCache *cache);
size_t ass_font_fallback_reject_count(ASS_FontFallbackCache *cache);

/*
 * Reject pathological event text before any per-glyph allocation. The check
 * is observable through ASS_FONT_SELECT_TEXT_TOO_LONG.
 */
ASS_FontSelectStatus ass_font_fallback_check_text(size_t bytes,
                                                   size_t codepoints);

#endif /* LIBASS_FONT_FALLBACK_H */
