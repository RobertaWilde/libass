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

#include <stdarg.h>
#include <stdbool.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32) || defined(__CYGWIN__)
#include <unistd.h>
#endif

#include "ass.h"
#include "ass_font_fallback.h"

#ifndef TEST_FONT1
#define TEST_FONT1 "compare/test/font1.ttf"
#endif
#ifndef TEST_FONT2
#define TEST_FONT2 "compare/test/font2.otf"
#endif

static int failures;
static int rejection_logs;

static void message_cb(int level, const char *fmt, va_list va, void *data)
{
    (void) data;
    (void) level;
    (void) va;
    (void) fmt;
}

static void count_rejection_cb(int level, const char *fmt, va_list va, void *data)
{
    (void) level;
    (void) va;
    (void) data;
    if (strstr(fmt, "font fallback rejected"))
        rejection_logs++;
}

static char *read_file(const char *path, size_t *size)
{
    FILE *file = fopen(path, "rb");
    if (!file)
        return NULL;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return NULL;
    }
    long length = ftell(file);
    if (length <= 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    char *data = malloc(length);
    if (data && fread(data, 1, length, file) != (size_t) length) {
        free(data);
        data = NULL;
    }
    fclose(file);
    *size = length;
    return data;
}

static int count_pixels(ASS_Image *images, int *image_count)
{
    int pixels = 0;
    *image_count = 0;
    for (; images; images = images->next) {
        (*image_count)++;
        for (int y = 0; y < images->h; y++)
            for (int x = 0; x < images->w; x++)
                pixels += images->bitmap[y * images->stride + x] > 0;
    }
    return pixels;
}

static int render_text(ASS_Library *library, ASS_Renderer *renderer,
                       const char *font, const char *text)
{
    const char *header =
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 640\nPlayResY: 360\n"
        "[V4+ Styles]\nFormat: Name, Fontname, Fontsize, PrimaryColour, "
        "SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, "
        "StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, "
        "Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n";
    const char *events =
        "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, "
        "MarginV, Effect, Text\n";
    size_t size = strlen(header) + strlen(events) + strlen(font) +
        strlen(text) + 256;
    char *script = malloc(size);
    if (!script)
        return 0;
    snprintf(script, size, "%s"
             "Style: Default,%s,48,&H00FFFFFF,&H000000FF,&H00000000,"
             "&H00000000,0,0,0,0,100,100,0,0,1,2,0,2,10,10,10,1\n%s"
             "Dialogue: 0,0:00:00.00,0:00:01.00,Default,,0,0,0,,%s\n",
             header, font, events, text);

    ASS_Track *track = ass_read_memory(library, script, strlen(script),
                                       "UTF-8");
    if (!track) {
        free(script);
        return 0;
    }

    int change = 0, image_count = 0;
    ASS_Image *images = ass_render_frame(renderer, track, 0, &change);
    int pixels = count_pixels(images, &image_count);
    ass_free_track(track);
    free(script);
    return pixels;
}

static bool check_glyph_any(void *priv, uint32_t codepoint)
{
    (void) priv;
    (void) codepoint;
    return true;
}

static void destroy_font_priv(void *priv)
{
    free(priv);
}

static unsigned read_be16(const unsigned char *p)
{
    return (unsigned) p[0] << 8 | p[1];
}

static unsigned read_be32(const unsigned char *p)
{
    return (unsigned) p[0] << 24 | (unsigned) p[1] << 16 |
        (unsigned) p[2] << 8 | p[3];
}

static char *make_corrupt_loca(const char *path, size_t *size)
{
    char *data = read_file(path, size);
    if (!data || *size < 12)
        return NULL;
    unsigned tables = read_be16((unsigned char *) data + 4);
    for (unsigned i = 0; i < tables; i++) {
        size_t record = 12 + 16 * i;
        if (record + 16 > *size)
            break;
        if (memcmp(data + record, "loca", 4) != 0)
            continue;
        unsigned offset = read_be32((unsigned char *) data + record + 8);
        unsigned length = read_be32((unsigned char *) data + record + 12);
        if ((size_t) offset + length > *size) {
            free(data);
            return NULL;
        }
        memset(data + offset, 0x80, length);
        return data;
    }
    free(data);
    return NULL;
}

static char *write_temp_font(const void *data, size_t size)
{
#if defined(_WIN32) && !defined(__CYGWIN__)
    char *path = _tempnam(NULL, "libass-fallback");
    if (!path)
        return NULL;
    FILE *file = fopen(path, "wb");
#else
    char path[] = "/tmp/libass-fallback-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0)
        return NULL;
    FILE *file = fdopen(fd, "wb");
#endif
    if (!file) {
        remove(path);
#if defined(_WIN32) && !defined(__CYGWIN__)
        free(path);
#else
        close(fd);
#endif
        return NULL;
    }
    if (fwrite(data, 1, size, file) != size) {
        fclose(file);
        remove(path);
#if defined(_WIN32) && !defined(__CYGWIN__)
        free(path);
#endif
        return NULL;
    }
    fclose(file);
#if defined(_WIN32) && !defined(__CYGWIN__)
    return path;
#else
    return strdup(path);
#endif
}

static ASS_FontProvider *add_path_font(ASS_Renderer *renderer,
                                       const char *family, const char *path)
{
    ASS_FontProviderFuncs funcs = {
        .check_glyph = check_glyph_any,
        .destroy_font = destroy_font_priv,
    };
    ASS_FontProvider *provider = ass_create_font_provider(renderer, &funcs,
                                                          NULL);
    if (!provider)
        return NULL;
    int *priv = calloc(1, sizeof(*priv));
    if (!priv) {
        ass_font_provider_free(provider);
        return NULL;
    }

    char *families[] = {(char *) family};
    char *fullnames[] = {(char *) family};
    ASS_FontProviderMetaData meta = {
        .families = families,
        .n_family = 1,
        .fullnames = fullnames,
        .n_fullname = 1,
        .weight = 400,
    };
    if (!ass_font_provider_add_font(provider, &meta, path, 0, priv)) {
        ass_font_provider_free(provider);
        return NULL;
    }
    return provider;
}

static void test_multilingual_fallback(void)
{
    size_t size1 = 0, size2 = 0;
    char *font1 = read_file(TEST_FONT1, &size1);
    char *font2 = read_file(TEST_FONT2, &size2);
    if (!font1 || !font2 || size1 > INT_MAX || size2 > INT_MAX) {
        failures++;
        free(font1);
        free(font2);
        return;
    }

    ASS_Library *library = ass_library_init();
    ass_set_message_cb(library, message_cb, NULL);
    ass_add_font(library, "font1.ttf", font1, (int) size1);
    ass_add_font(library, "font2.otf", font2, (int) size2);
    free(font1);
    free(font2);

    ASS_Renderer *renderer = ass_renderer_init(library);
    ass_set_frame_size(renderer, 640, 360);
    ass_set_storage_size(renderer, 640, 360);
    ass_set_fonts(renderer, NULL, NULL, ASS_FONTPROVIDER_NONE, NULL, 1);

    int pixels = render_text(library, renderer, "MissingFont", "A \xC4\x89");
    if (pixels < 100)
        failures++;

    ass_renderer_done(renderer);
    ass_library_done(library);
}

static void test_invalid_fonts(void)
{
    size_t size1 = 0, size2 = 0;
    char *font1 = read_file(TEST_FONT1, &size1);
    char *font2 = read_file(TEST_FONT2, &size2);
    if (!font1 || !font2 || size1 > INT_MAX || size2 > INT_MAX) {
        failures++;
        free(font1);
        free(font2);
        return;
    }

    ASS_Library *library = ass_library_init();
    ass_set_message_cb(library, count_rejection_cb, NULL);
    ass_add_font(library, "font1.ttf", font1, (int) size1);
    ass_add_font(library, "font2.otf", font2, (int) size2);
    free(font1);
    free(font2);

    ASS_Renderer *renderer = ass_renderer_init(library);
    ass_set_frame_size(renderer, 640, 360);
    ass_set_storage_size(renderer, 640, 360);
    ass_set_fonts(renderer, NULL, NULL, ASS_FONTPROVIDER_NONE, NULL, 1);

    const char *forged = "this is not a font";
    char *forged_path = write_temp_font(forged, strlen(forged));
    ASS_FontProvider *provider1 = forged_path ?
        add_path_font(renderer, "ForgedFont", forged_path) : NULL;
    if (!provider1) {
        failures++;
    } else {
        rejection_logs = 0;
        if (render_text(library, renderer, "ForgedFont", "A") < 100 ||
            !rejection_logs)
            failures++;
    }

    size_t corrupt_size = 0;
    char *corrupt = make_corrupt_loca(TEST_FONT1, &corrupt_size);
    char *corrupt_path = corrupt ?
        write_temp_font(corrupt, corrupt_size) : NULL;
    free(corrupt);
    ASS_FontProvider *provider2 = corrupt_path ?
        add_path_font(renderer, "CorruptFont", corrupt_path) : NULL;
    if (!provider2) {
        failures++;
    } else {
        rejection_logs = 0;
        if (render_text(library, renderer, "CorruptFont", "A") < 100 ||
            !rejection_logs)
            failures++;
    }

    if (provider1)
        ass_font_provider_free(provider1);
    if (provider2)
        ass_font_provider_free(provider2);
    if (forged_path)
        remove(forged_path);
    if (corrupt_path)
        remove(corrupt_path);
    free(forged_path);
    free(corrupt_path);
    ass_renderer_done(renderer);
    ass_library_done(library);
}

static void test_cache_limits(void)
{
    ASS_FontFallbackCache *cache = ass_font_fallback_cache_new(8, 65536);
    if (!cache) {
        failures++;
        return;
    }

    for (int i = 0; i < 1000; i++) {
        char family[64];
        snprintf(family, sizeof(family), "family-%d", i);
        ASS_FontFallbackKey key = {
            .family = family,
            .codepoint = (uint32_t) i,
        };
        ASS_FontFallbackCandidate candidate = {
            .uid = i + 1,
            .path = "/some/path/to/a/font/file.ttf",
            .postscript_name = "Some-PostScript-Name",
        };
        ass_font_fallback_put(cache, &key, ASS_FONT_SELECT_OK, &candidate);
        ass_font_fallback_reject(cache, i + 1, (uint32_t) i);
    }

    if (ass_font_fallback_cache_entries(cache) > 8 ||
        ass_font_fallback_cache_bytes(cache) > 65536 ||
        ass_font_fallback_reject_count(cache) >
            ASS_FONT_FALLBACK_REJECT_ENTRIES)
        failures++;
    ass_font_fallback_cache_free(cache);
}

static void test_overlong_text(void)
{
    if (ass_font_fallback_check_text(ASS_FONT_FALLBACK_TEXT_BYTES + 1, 0) !=
            ASS_FONT_SELECT_TEXT_TOO_LONG ||
        ass_font_fallback_check_text(0,
            ASS_FONT_FALLBACK_TEXT_CODEPOINTS + 1) !=
            ASS_FONT_SELECT_TEXT_TOO_LONG)
        failures++;
}

int main(void)
{
    test_multilingual_fallback();
    test_invalid_fonts();
    test_cache_limits();
    test_overlong_text();

    if (failures) {
        fprintf(stderr, "font fallback tests failed: %d\n", failures);
        return 1;
    }
    puts("font fallback tests passed");
    return 0;
}
