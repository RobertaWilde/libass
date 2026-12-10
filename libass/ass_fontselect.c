/*
 * Copyright (C) 2006 Evgeniy Stepanov <eugeni.stepanov@gmail.com>
 * Copyright (C) 2011 Grigori Goronzy <greg@chown.ath.cx>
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

#include <stdlib.h>
#include <stdio.h>
#include <limits.h>
#include <assert.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <inttypes.h>
#include <limits.h>
#include <ft2build.h>
#include <sys/types.h>
#include FT_FREETYPE_H
#include FT_SFNT_NAMES_H
#include FT_TRUETYPE_IDS_H
#include FT_TRUETYPE_TABLES_H

#include "ass_utils.h"
#include "ass.h"
#include "ass_library.h"
#include "ass_filesystem.h"
#include "ass_fontselect.h"
#include "ass_font_fallback.h"
#include "ass_fontconfig.h"
#include "ass_coretext.h"
#include "ass_directwrite.h"
#include "ass_font.h"
#include "ass_string.h"

#define ABS(x) ((x) < 0 ? -(x) : (x))
#define MAX_FULLNAME 100

// internal font database element
// all strings are utf-8
struct font_info {
    int uid;            // unique font face id

    char **families;    // family name
    char **fullnames;   // list of localized fullnames (e.g. Arial Bold Italic)
    int n_family;
    int n_fullname;

    FT_Long style_flags;
    int weight;           // TrueType scale, 100-900

    // how to access this face
    char *path;            // absolute path
    int index;             // font index inside font collections
    uint64_t source_stamp; // fingerprint used to notice replaced files
    bool source_stamp_valid;
    bool source_changed;

    char *postscript_name; // can be used as an alternative to index to
                           // identify a font inside a collection

    char *extended_family;

    // font source
    ASS_FontProvider *provider;

    // private data for callbacks
    void *priv;

    // unused if the provider has a check_postscript function
    bool is_postscript;
};

struct font_selector {
    ASS_Library *library;
    FT_Library ftlibrary;

    // uid counter
    int uid;

    // Bounded fallback decisions and rejected face/codepoint pairs.
    ASS_FontFallbackCache *fallback;

    // fallbacks
    char *family_default;
    char *path_default;
    int index_default;

    // font database
    int n_font;
    int alloc_font;
    ASS_FontInfo *font_infos;

    ASS_FontProvider *default_provider;
    ASS_FontProvider *embedded_provider;
};

struct font_provider {
    ASS_FontSelector *parent;
    ASS_FontProviderFuncs funcs;
    void *priv;
};

typedef struct font_data_ft FontDataFT;
struct font_data_ft {
    ASS_Library *lib;
    FT_Face face;
    int idx;
};

static bool check_glyph_ft(void *data, uint32_t codepoint)
{
    FontDataFT *fd = (FontDataFT *)data;

    if (!codepoint)
        return true;

    return !!FT_Get_Char_Index(fd->face, codepoint);
}

static void destroy_font_ft(void *data)
{
    FontDataFT *fd = (FontDataFT *)data;

    FT_Done_Face(fd->face);
    free(fd);
}

static size_t
get_data_embedded(void *data, unsigned char *buf, size_t offset, size_t len)
{
    FontDataFT *ft = (FontDataFT *)data;
    ASS_Fontdata *fd = ft->lib->fontdata;
    int i = ft->idx;

    if (buf == NULL)
        return fd[i].size;

    if (offset >= fd[i].size)
        return 0;

    if (len > fd[i].size - offset)
        len = fd[i].size - offset;

    memcpy(buf, fd[i].data + offset, len);
    return len;
}

static ASS_FontProviderFuncs ft_funcs = {
    .get_data          = get_data_embedded,
    .check_glyph       = check_glyph_ft,
    .destroy_font      = destroy_font_ft,
};

static void load_fonts_from_dir(ASS_Library *library, const char *dir)
{
    ASS_Dir d;
    if (!ass_open_dir(&d, dir))
        return;
    while (true) {
        const char *name = ass_read_dir(&d);
        if (!name)
            break;
        if (name[0] == '.')
            continue;
        const char *path = ass_current_file_path(&d);
        if (!path)
            continue;
        ass_msg(library, MSGL_INFO, "Loading font file '%s'", path);
        size_t size = 0;
        void *data = ass_load_file(library, path, FN_DIR_LIST, &size);
        if (data) {
            ass_add_font(library, name, data, size);
            free(data);
        }
    }
    ass_close_dir(&d);
}

/**
 * \brief Create a bare font provider.
 * \param selector parent selector. The provider will be attached to it.
 * \param funcs callback/destroy functions
 * \param data private data of the provider
 * \return the font provider
 */
ASS_FontProvider *
ass_font_provider_new(ASS_FontSelector *selector, ASS_FontProviderFuncs *funcs,
                      void *data)
{
    assert(funcs->check_glyph && funcs->destroy_font);

    ASS_FontProvider *provider = calloc(1, sizeof(ASS_FontProvider));
    if (provider == NULL)
        return NULL;

    provider->parent   = selector;
    provider->funcs    = *funcs;
    provider->priv     = data;

    return provider;
}

/**
 * Free all data associated with a FontInfo struct. Handles FontInfo structs
 * with incomplete allocations well.
 *
 * \param info FontInfo struct to free associated data from
 */
static void ass_font_provider_free_fontinfo(ASS_FontInfo *info)
{
    int j;

    if (info->fullnames) {
        for (j = 0; j < info->n_fullname; j++)
            free(info->fullnames[j]);
        free(info->fullnames);
    }

    if (info->families) {
        for (j = 0; j < info->n_family; j++)
            free(info->families[j]);
        free(info->families);
    }

    if (info->path)
        free(info->path);

    if (info->postscript_name)
        free(info->postscript_name);

    if (info->extended_family)
        free(info->extended_family);
}

/**
 * \brief Read basic metadata (names, weight, slant) from a FreeType face,
 * as required for the FontSelector for matching and sorting.
 * \param lib FreeType library
 * \param face FreeType face
 * \param fallback_family_name family name from outside source, used as last resort
 * \param info metadata, returned here
 * \return success
 */
static bool
get_font_info(FT_Library lib, FT_Face face, const char *fallback_family_name,
              ASS_FontProviderMetaData *info)
{
    int i;
    int num_fullname = 0;
    int num_family   = 0;
    int num_names = FT_Get_Sfnt_Name_Count(face);
    char *fullnames[MAX_FULLNAME];
    char *families[MAX_FULLNAME];

    // we're only interested in outlines
    if (!(face->face_flags & FT_FACE_FLAG_SCALABLE))
        return false;

    for (i = 0; i < num_names; i++) {
        FT_SfntName name;

        if (FT_Get_Sfnt_Name(face, i, &name))
            continue;

        if (name.platform_id == TT_PLATFORM_MICROSOFT &&
                (name.name_id == TT_NAME_ID_FULL_NAME ||
                 name.name_id == TT_NAME_ID_FONT_FAMILY)) {
            char buf[1024];
            ass_utf16be_to_utf8(buf, sizeof(buf), (uint8_t *)name.string,
                                name.string_len);

            if (name.name_id == TT_NAME_ID_FULL_NAME && num_fullname < MAX_FULLNAME) {
                fullnames[num_fullname] = strdup(buf);
                if (fullnames[num_fullname] == NULL)
                    goto error;
                num_fullname++;
            }

            if (name.name_id == TT_NAME_ID_FONT_FAMILY && num_family < MAX_FULLNAME) {
                families[num_family] = strdup(buf);
                if (families[num_family] == NULL)
                    goto error;
                num_family++;
            }
        }

    }

    // check if we got a valid family - if not, use
    // whatever the font provider or FreeType gives us
    if (num_family == 0 && (fallback_family_name || face->family_name)) {
        families[0] =
            strdup(fallback_family_name ? fallback_family_name : face->family_name);
        if (families[0] == NULL)
            goto error;
        num_family++;
    }

    // we absolutely need a name
    if (num_family == 0)
        goto error;

    // calculate sensible weight
    info->weight = ass_face_get_weight(face);
    info->style_flags = ass_face_get_style_flags(face);

    info->postscript_name = (char *)FT_Get_Postscript_Name(face);
    info->is_postscript = ass_face_is_postscript(face);

    if (num_family) {
        info->families = calloc(num_family, sizeof(char *));
        if (info->families == NULL)
            goto error;
        memcpy(info->families, &families, sizeof(char *) * num_family);
        info->n_family = num_family;
    }

    if (num_fullname) {
        info->fullnames = calloc(num_fullname, sizeof(char *));
        if (info->fullnames == NULL)
            goto error;
        memcpy(info->fullnames, &fullnames, sizeof(char *) * num_fullname);
        info->n_fullname = num_fullname;
    }

    return true;

error:
    for (i = 0; i < num_family; i++)
        free(families[i]);

    for (i = 0; i < num_fullname; i++)
        free(fullnames[i]);

    free(info->families);
    free(info->fullnames);

    info->families = info->fullnames = NULL;
    info->n_family = info->n_fullname = 0;

    return false;
}

/**
 * \brief Free the dynamically allocated fields of metadata
 * created by get_font_info.
 * \param meta metadata created by get_font_info
 */
static void free_font_info(ASS_FontProviderMetaData *meta)
{
    if (meta->families) {
        for (int i = 0; i < meta->n_family; i++)
            free(meta->families[i]);
        free(meta->families);
    }

    if (meta->fullnames) {
        for (int i = 0; i < meta->n_fullname; i++)
            free(meta->fullnames[i]);
        free(meta->fullnames);
    }
}

static bool font_source_stamp(const char *path, uint64_t *stamp)
{
    if (!path)
        return false;
#if defined(_WIN32) && !defined(__CYGWIN__)
    struct _stat64 st;
    if (_stat64(path, &st) != 0)
        return false;
#else
    struct stat st;
    if (stat(path, &st) != 0)
        return false;
#endif
    uint64_t value = (uint64_t) st.st_size;
    value ^= (uint64_t) st.st_mtime * UINT64_C(0x9e3779b97f4a7c15);
#if !defined(_WIN32) || defined(__CYGWIN__)
    value ^= (uint64_t) st.st_ino;
#endif
    *stamp = value;
    return true;
}

static bool font_source_replaced(ASS_FontInfo *info)
{
    uint64_t stamp;
    if (info->source_changed || !info->source_stamp_valid ||
        !font_source_stamp(info->path, &stamp))
        return false;
    if (stamp == info->source_stamp)
        return false;
    info->source_stamp = stamp;
    info->source_changed = true;
    return true;
}

/**
 * \brief Add a font to a font provider.
 * \param provider the font provider
 * \param meta basic metadata of the font
 * \param path path to the font file, or NULL
 * \param index face index inside the file (-1 to look up by PostScript name)
 * \param data private data for the font; ownership is taken regardless
 *             of the result (released via destroy_font on failure)
 * \return success
 */
bool
ass_font_provider_add_font(ASS_FontProvider *provider,
                           ASS_FontProviderMetaData *meta, const char *path,
                           int index, void *data)
{
    int i;
    ASS_FontSelector *selector = provider->parent;
    ASS_FontInfo *info = NULL;
    ASS_FontProviderMetaData implicit_meta = {0};

    ass_font_fallback_lock(selector->fallback);

    if (!meta->n_family) {
        FT_Face face;
        if (provider->funcs.get_font_index)
            index = provider->funcs.get_font_index(data);
        if (!path) {
            ASS_FontStream stream = {
                .func = provider->funcs.get_data,
                .priv = data,
            };
            // This name is only used in an error message, so use
            // our best name but don't panic if we don't have any.
            // Prefer PostScript name because it is unique.
            const char *name = meta->postscript_name ?
                meta->postscript_name : meta->extended_family;
            face = ass_face_stream(selector->library, selector->ftlibrary,
                                   name, &stream, index);
        } else {
            face = ass_face_open(selector->library, selector->ftlibrary,
                                 path, meta->postscript_name, index);
        }
        if (!face)
            goto error;
        if (!get_font_info(selector->ftlibrary, face, meta->extended_family,
                           &implicit_meta)) {
            FT_Done_Face(face);
            goto error;
        }
        if (implicit_meta.postscript_name) {
            implicit_meta.postscript_name =
                strdup(implicit_meta.postscript_name);
            if (!implicit_meta.postscript_name) {
                FT_Done_Face(face);
                goto error;
            }
        }
        FT_Done_Face(face);
        implicit_meta.extended_family = meta->extended_family;
        meta = &implicit_meta;
    }

#if 0
    int j;
    printf("new font:\n");
    printf("  families: ");
    for (j = 0; j < meta->n_family; j++)
        printf("'%s' ", meta->families[j]);
    printf("\n");
    printf("  fullnames: ");
    for (j = 0; j < meta->n_fullname; j++)
        printf("'%s' ", meta->fullnames[j]);
    printf("\n");
    printf("  style_flags: %lx\n", meta->style_flags);
    printf("  weight: %d\n", meta->weight);
    printf("  path: %s\n", path);
    printf("  index: %d\n", index);
#endif

    // check size
    if (selector->n_font >= selector->alloc_font) {
        selector->alloc_font = FFMAX(1, 2 * selector->alloc_font);
        selector->font_infos = realloc(selector->font_infos,
                selector->alloc_font * sizeof(ASS_FontInfo));
    }

    // copy over metadata
    info = selector->font_infos + selector->n_font;
    memset(info, 0, sizeof(ASS_FontInfo));

    // set uid
    info->uid = selector->uid++;

    info->style_flags   = meta->style_flags;
    info->weight        = meta->weight;
    info->n_fullname    = meta->n_fullname;
    info->n_family      = meta->n_family;
    info->is_postscript = meta->is_postscript;

    info->families = calloc(meta->n_family, sizeof(char *));
    if (info->families == NULL)
        goto error;

    if (meta->n_fullname) {
        info->fullnames = calloc(meta->n_fullname, sizeof(char *));
        if (info->fullnames == NULL)
            goto error;
    }

    for (i = 0; i < info->n_family; i++) {
        info->families[i] = strdup(meta->families[i]);
        if (info->families[i] == NULL)
            goto error;
    }

    for (i = 0; i < info->n_fullname; i++) {
        info->fullnames[i] = strdup(meta->fullnames[i]);
        if (info->fullnames[i] == NULL)
            goto error;
    }

    if (meta->postscript_name) {
        info->postscript_name = strdup(meta->postscript_name);
        if (info->postscript_name == NULL)
            goto error;
    }

    if (meta->extended_family) {
        info->extended_family = strdup(meta->extended_family);
        if (info->extended_family == NULL)
            goto error;
    }

    if (path) {
        info->path = strdup(path);
        if (info->path == NULL)
            goto error;
        info->source_stamp_valid = font_source_stamp(path,
                                                     &info->source_stamp);
    }

    info->index = index;
    info->priv  = data;
    info->provider = provider;

    selector->n_font++;
    ass_font_fallback_clear(selector->fallback);

    free_font_info(&implicit_meta);
    free(implicit_meta.postscript_name);

    ass_font_fallback_unlock(selector->fallback);
    return true;

error:
    if (info)
        ass_font_provider_free_fontinfo(info);

    free_font_info(&implicit_meta);
    free(implicit_meta.postscript_name);
    provider->funcs.destroy_font(data);

    ass_font_fallback_unlock(selector->fallback);
    return false;
}

/**
 * \brief Clean up font database. Deletes all fonts that have an invalid
 * font provider (NULL).
 * \param selector the font selector
 */
static void ass_fontselect_cleanup(ASS_FontSelector *selector)
{
    int i, w;

    for (i = 0, w = 0; i < selector->n_font; i++) {
        ASS_FontInfo *info = selector->font_infos + i;

        // update write pointer
        if (info->provider != NULL) {
            // rewrite, if needed
            if (w != i)
                memcpy(selector->font_infos + w, selector->font_infos + i,
                        sizeof(ASS_FontInfo));
            w++;
        }

    }

    selector->n_font = w;
}

void ass_font_provider_free(ASS_FontProvider *provider)
{
    int i;
    ASS_FontSelector *selector = provider->parent;

    ass_font_fallback_lock(selector->fallback);

    // free all fonts and mark their entries
    for (i = 0; i < selector->n_font; i++) {
        ASS_FontInfo *info = selector->font_infos + i;

        if (info->provider == provider) {
            ass_font_provider_free_fontinfo(info);
            info->provider->funcs.destroy_font(info->priv);
            info->provider = NULL;
        }

    }

    // delete marked entries
    ass_fontselect_cleanup(selector);

    // free private data of the provider
    if (provider->funcs.destroy_provider)
        provider->funcs.destroy_provider(provider->priv);

    ass_font_fallback_clear(selector->fallback);
    ass_font_fallback_unlock(selector->fallback);
    free(provider);
}

static bool check_postscript(ASS_FontInfo *fi)
{
    ASS_FontProvider *provider = fi->provider;
    assert(provider);

    if (provider->funcs.check_postscript)
        return provider->funcs.check_postscript(fi->priv);
    else
        return fi->is_postscript;
}

/**
 * \brief Return whether the given font is in the given family.
 */
static bool matches_family_name(ASS_FontInfo *f, const char *family,
                                bool match_extended_family)
{
    for (int i = 0; i < f->n_family; i++) {
        if (ass_strcasecmp(f->families[i], family) == 0)
            return true;
    }
    if (match_extended_family && f->extended_family) {
        if (ass_strcasecmp(f->extended_family, family) == 0)
            return true;
    }
    return false;
}

/**
 * \brief Return whether the given font has the given fullname or
 * PostScript name depending on whether it has PostScript outlines.
 */
static bool matches_full_or_postscript_name(ASS_FontInfo *f,
                                            const char *fullname)
{
    bool matches_fullname = false;
    bool matches_postscript_name = false;

    for (int i = 0; i < f->n_fullname; i++) {
        if (ass_strcasecmp(f->fullnames[i], fullname) == 0) {
            matches_fullname = true;
            break;
        }
    }

    if (f->postscript_name != NULL &&
        ass_strcasecmp(f->postscript_name, fullname) == 0)
        matches_postscript_name = true;

    if (matches_fullname == matches_postscript_name)
        return matches_fullname;

    if (check_postscript(f))
        return matches_postscript_name;
    else
        return matches_fullname;
}

/**
 * \brief Compare attributes of font (a) against a font request (req). Returns
 * a matching score - the lower the better.
 * Ignores font names/families!
 * \param a font
 * \param b font request
 * \return matching score
 */
static unsigned font_attributes_similarity(ASS_FontInfo *a, ASS_FontInfo *req)
{
    unsigned score = 0;

    // Assign score for italics mismatch
    if ((req->style_flags & FT_STYLE_FLAG_ITALIC) &&
        !(a->style_flags & FT_STYLE_FLAG_ITALIC))
        score += 1;
    else if (!(req->style_flags & FT_STYLE_FLAG_ITALIC) &&
             (a->style_flags & FT_STYLE_FLAG_ITALIC))
        score += 4;

    int a_weight = a->weight;

    // Offset effective weight for faux-bold (only if font isn't flagged as bold)
    if ((req->weight > a->weight + 150) && !(a->style_flags & FT_STYLE_FLAG_BOLD))
        a_weight += 120;

    // Assign score for weight mismatch
    score += (73 * ABS(a_weight - req->weight)) / 256;

    return score;
}

#if 0
// dump font information
static void font_info_dump(ASS_FontInfo *font_infos, size_t len)
{
    int i, j;

    // dump font infos
    for (i = 0; i < len; i++) {
        printf("font %d\n", i);
        printf("  families: ");
        for (j = 0; j < font_infos[i].n_family; j++)
            printf("'%s' ", font_infos[i].families[j]);
        printf("  fullnames: ");
        for (j = 0; j < font_infos[i].n_fullname; j++)
            printf("'%s' ", font_infos[i].fullnames[j]);
        printf("\n");
        printf("  slant: %d\n", font_infos[i].slant);
        printf("  weight: %d\n", font_infos[i].weight);
        printf("  path: %s\n", font_infos[i].path);
        printf("  index: %d\n", font_infos[i].index);
        printf("  score: %d\n", font_infos[i].score);

    }
}
#endif

static bool check_glyph(ASS_FontInfo *fi, uint32_t code)
{
    ASS_FontProvider *provider = fi->provider;
    assert(provider && provider->funcs.check_glyph);

    return provider->funcs.check_glyph(fi->priv, code);
}

static char *
find_font(ASS_FontSelector *priv,
          ASS_FontProviderMetaData meta, bool match_extended_family,
          unsigned bold, unsigned italic,
          int *index, char **postscript_name, int *uid, ASS_FontStream *stream,
          uint32_t code, bool *name_match)
{
    ASS_FontInfo req = {0};
    ASS_FontInfo *selected = NULL;

    // do we actually have any fonts?
    if (!priv->n_font)
        return NULL;

    // fill font request
    req.style_flags = (italic ? FT_STYLE_FLAG_ITALIC : 0);
    req.weight      = bold;

    // Match font family name against font list
    unsigned score_min = UINT_MAX;
    for (int i = 0; i < meta.n_fullname; i++) {
        const char *fullname = meta.fullnames[i];

        for (int x = 0; x < priv->n_font; x++) {
            ASS_FontInfo *font = &priv->font_infos[x];
            unsigned score = UINT_MAX;

            if (matches_family_name(font, fullname, match_extended_family)) {
                // If there's a family match, compare font attributes
                // to determine best match in that particular family
                score = font_attributes_similarity(font, &req);
                *name_match = true;
            } else if (matches_full_or_postscript_name(font, fullname)) {
                // If we don't have any match, compare fullnames against request
                // if there is a match now, assign lowest score possible. This means
                // the font should be chosen instantly, without further search.
                score = 0;
                *name_match = true;
            }

            // Consider updating idx if score is better than current minimum
            if (score < score_min) {
                // Check if the font has the requested glyph.
                // We are doing this here, for every font face, because
                // coverage might differ between the variants of a font
                // family. In practice, it is common that the regular
                // style has the best coverage while bold/italic/etc
                // variants cover less (e.g. FreeSans family).
                // We want to be able to match even if the closest variant
                // does not have the requested glyph, but another member
                // of the family has the glyph.
                bool replaced = font_source_replaced(font);
                if (replaced) {
                    ass_msg(priv->library, MSGL_WARN,
                            "Font source changed on disk: uid=%d path=%s",
                            font->uid, font->path);
                    ass_font_fallback_clear(priv->fallback);
                }
                if (!font->source_changed && !check_glyph(font, code))
                    continue;

                // Metadata can lie or become stale if the font file was
                // replaced. Rejections are recorded after a real glyph
                // lookup in ass_font_select_face.
                if (ass_font_fallback_is_rejected(priv->fallback,
                                                  font->uid, code))
                    continue;

                score_min = score;
                selected = font;
            }

            // Lowest possible score instantly matches; this is typical
            // for fullname matches, but can also occur with family matches.
            if (score == 0)
                break;
        }

        // The list of names is sorted by priority. If we matched anything,
        // we can and should stop.
        if (selected != NULL)
            break;
    }

    // found anything?
    char *result = NULL;
    if (selected) {
        ASS_FontProvider *provider = selected->provider;

        // successfully matched, set up return values
        *postscript_name = selected->postscript_name;
        *uid   = selected->uid;

        // use lazy evaluation for index if applicable
        if (provider->funcs.get_font_index) {
            *index = provider->funcs.get_font_index(selected->priv);
        } else
            *index = selected->index;

        // set up memory stream if there is no path
        if (selected->path == NULL) {
            stream->func = provider->funcs.get_data;
            stream->priv = selected->priv;
            // Prefer PostScript name because it is unique. This is only
            // used for display purposes so it doesn't matter that much,
            // though.
            if (selected->postscript_name)
                result = selected->postscript_name;
            else
                result = selected->families[0];
        } else
            result = selected->path;

    }

    return result;
}

static char *select_font(ASS_FontSelector *priv,
                         const char *family, bool match_extended_family,
                         unsigned bold, unsigned italic,
                         int *index, char **postscript_name, int *uid,
                         ASS_FontStream *stream, uint32_t code,
                         bool *name_match_out)
{
    ASS_FontProvider *default_provider = priv->default_provider;
    ASS_FontProviderMetaData meta = {0};
    char *result = NULL;
    bool name_match = false;

    if (family == NULL)
        return NULL;

    ASS_FontProviderMetaData default_meta = {
        .n_fullname = 1,
        .fullnames  = (char **)&family,
    };

    // Get a list of substitutes if applicable, and use it for matching.
    if (default_provider && default_provider->funcs.get_substitutions) {
        default_provider->funcs.get_substitutions(default_provider->priv,
                                                  family, &meta);
    }

    if (!meta.n_fullname) {
        free(meta.fullnames);
        meta = default_meta;
    }

    result = find_font(priv, meta, match_extended_family,
                       bold, italic, index, postscript_name, uid,
                       stream, code, &name_match);
    if (name_match_out)
        *name_match_out = name_match;

    // If no matching font was found, it might not exist in the font list
    // yet. Call the match_fonts callback to fill in the missing fonts
    // on demand, and retry the search for a match.
    if (result == NULL && name_match == false && default_provider &&
            default_provider->funcs.match_fonts) {
        // TODO: consider changing the API to make more efficient
        // implementations possible.
        for (int i = 0; i < meta.n_fullname; i++) {
            default_provider->funcs.match_fonts(default_provider->priv,
                                                priv->library, default_provider,
                                                meta.fullnames[i]);
        }
        result = find_font(priv, meta, match_extended_family,
                           bold, italic, index, postscript_name, uid,
                           stream, code, &name_match);
    }

    // cleanup
    if (meta.fullnames != default_meta.fullnames) {
        for (int i = 0; i < meta.n_fullname; i++)
            free(meta.fullnames[i]);
        free(meta.fullnames);
    }

    return result;
}

/*
 * Last-resort search across the whole font database. This is used when the
 * requested family is absent and no platform fallback exists, for example
 * when only embedded fonts are available. It may return a font with an
 * unrelated name, but only if the font really contains the codepoint.
 */
static char *find_any_font(ASS_FontSelector *priv,
                           unsigned bold, unsigned italic,
                           int *index, char **postscript_name, int *uid,
                           ASS_FontStream *stream, uint32_t code)
{
    ASS_FontInfo req = {0};
    ASS_FontInfo *selected = NULL;
    unsigned score_min = UINT_MAX;

    req.style_flags = italic ? FT_STYLE_FLAG_ITALIC : 0;
    req.weight = bold;

    for (int i = 0; i < priv->n_font; i++) {
        ASS_FontInfo *font = &priv->font_infos[i];
        if (ass_font_fallback_is_rejected(priv->fallback, font->uid, code))
            continue;
        unsigned score = font_attributes_similarity(font, &req);
        if (selected && score >= score_min)
            continue;
        if (font_source_replaced(font)) {
            ass_msg(priv->library, MSGL_WARN,
                    "Font source changed on disk: uid=%d path=%s",
                    font->uid, font->path);
            ass_font_fallback_clear(priv->fallback);
        }
        if (!font->source_changed && !check_glyph(font, code))
            continue;
        score_min = score;
        selected = font;
    }

    if (!selected)
        return NULL;

    ASS_FontProvider *provider = selected->provider;
    *postscript_name = selected->postscript_name;
    *uid = selected->uid;
    if (provider->funcs.get_font_index)
        *index = provider->funcs.get_font_index(selected->priv);
    else
        *index = selected->index;

    if (selected->path == NULL) {
        stream->func = provider->funcs.get_data;
        stream->priv = selected->priv;
        return selected->postscript_name ? selected->postscript_name :
            selected->families[0];
    }
    return selected->path;
}


/**
 * \brief Find a font. Use default family or path if necessary.
 * \param family font family
 * \param treat_family_as_pattern treat family as fontconfig pattern
 * \param bold font weight value
 * \param italic font slant value
 * \param index out: font index inside a file
 * \param code: the character that should be present in the font, can be 0
 * \return font file path
*/
char *ass_font_select(ASS_FontSelector *priv,
                      const ASS_Font *font, int *index, char **postscript_name,
                      int *uid, ASS_FontStream *data, uint32_t code)
{
    char *res = 0;
    const char *family = font->desc.family.str;  // always zero-terminated
    unsigned bold = font->desc.bold;
    unsigned italic = font->desc.italic;
    ASS_FontProvider *default_provider = priv->default_provider;

    if (family && *family)
        res = select_font(priv, family, false, bold, italic, index,
                postscript_name, uid, data, code, NULL);

    if (!res && priv->family_default) {
        res = select_font(priv, priv->family_default, false, bold,
                italic, index, postscript_name, uid, data, code, NULL);
        if (res)
            ass_msg(priv->library, MSGL_WARN, "fontselect: Using default "
                    "font family: (%s, %d, %d) -> %s, %d, %s",
                    family, bold, italic, res, *index,
                    *postscript_name ? *postscript_name : "(none)");
    }

    if (!res && default_provider && default_provider->funcs.get_fallback) {
        const char *search_family = family;
        if (!search_family || !*search_family)
            search_family = "Arial";
        char *fallback_family = default_provider->funcs.get_fallback(
                default_provider->priv, priv->library, search_family, code);

        if (fallback_family) {
            res = select_font(priv, fallback_family, true, bold, italic,
                    index, postscript_name, uid, data, code, NULL);
            free(fallback_family);
        }
    }

    if (!res) {
        char *psname = NULL;
        int fallback_index = 0, fallback_uid = 0;
        ASS_FontStream fallback_stream = {0};
        res = find_any_font(priv, bold, italic, &fallback_index, &psname,
                            &fallback_uid, &fallback_stream, code);
        if (res) {
            *index = fallback_index;
            *postscript_name = psname;
            *uid = fallback_uid;
            *data = fallback_stream;
        }
    }

    if (!res && priv->path_default) {
        res = priv->path_default;
        *index = priv->index_default;
        ass_msg(priv->library, MSGL_WARN, "fontselect: Using default font: "
                "(%s, %d, %d) -> %s, %d, %s", family, bold, italic,
                priv->path_default, *index,
                *postscript_name ? *postscript_name : "(none)");
    }

    if (res)
        ass_msg(priv->library, MSGL_INFO,
                "fontselect: (%s, %d, %d) -> %s, %d, %s", family, bold,
                italic, res, *index, *postscript_name ? *postscript_name : "(none)");
    else
        ass_msg(priv->library, MSGL_WARN,
                "fontselect: failed to find any fallback with glyph 0x%X for font: "
                "(%s, %d, %d)", code, family, bold, italic);

    return res;
}

static bool make_fallback_candidate(ASS_FontSelector *priv,
                                    const ASS_Font *font, uint32_t code,
                                    ASS_FontFallbackCandidate *candidate,
                                    ASS_FontSelectStatus *status)
{
    const char *family = font->desc.family.str;
    unsigned bold = font->desc.bold;
    unsigned italic = font->desc.italic;
    ASS_FontProvider *default_provider = priv->default_provider;
    bool found_name_match = false;
    char *res = NULL;
    char *postscript_name = NULL;

    memset(candidate, 0, sizeof(*candidate));

    if (family && *family) {
        bool name_match = false;
        res = select_font(priv, family, false, bold, italic,
                          &candidate->index, &postscript_name,
                          &candidate->uid, &candidate->stream, code,
                          &name_match);
        found_name_match |= name_match;
    }

    if (!res && priv->family_default) {
        bool name_match = false;
        res = select_font(priv, priv->family_default, false, bold, italic,
                          &candidate->index, &postscript_name,
                          &candidate->uid, &candidate->stream, code,
                          &name_match);
        found_name_match |= name_match;
    }

    if (!res && default_provider && default_provider->funcs.get_fallback) {
        const char *search_family = family;
        if (!search_family || !*search_family)
            search_family = "Arial";
        char *fallback_family = default_provider->funcs.get_fallback(
                default_provider->priv, priv->library, search_family, code);
        if (fallback_family) {
            bool name_match = false;
            res = select_font(priv, fallback_family, true, bold, italic,
                              &candidate->index, &postscript_name,
                              &candidate->uid, &candidate->stream, code,
                              &name_match);
            found_name_match |= name_match;
            free(fallback_family);
        }
    }

    if (!res) {
        res = find_any_font(priv, bold, italic, &candidate->index,
                            &postscript_name, &candidate->uid,
                            &candidate->stream, code);
        if (res)
            found_name_match = true;
    }

    if (!res && priv->path_default &&
        !ass_font_fallback_is_rejected(priv->fallback, -1, code)) {
        candidate->path = strdup(priv->path_default);
        if (!candidate->path)
            goto error;
        candidate->index = priv->index_default;
        candidate->uid = -1;
        candidate->stream = (ASS_FontStream) {0};
        *status = ASS_FONT_SELECT_OK;
        return true;
    }

    if (!res) {
        *status = (priv->n_font && found_name_match) ?
            ASS_FONT_SELECT_NO_GLYPH : ASS_FONT_SELECT_NO_FONT;
        return false;
    }

    candidate->path = strdup(res);
    if (!candidate->path)
        goto error;
    if (postscript_name) {
        char *psname = strdup(postscript_name);
        if (!psname)
            goto error;
        candidate->postscript_name = psname;
    }
    *status = ASS_FONT_SELECT_OK;
    return true;

error:
    ass_font_fallback_candidate_done(candidate);
    *status = ASS_FONT_SELECT_INTERNAL_ERROR;
    return false;
}

static FT_Face open_fallback_candidate(ASS_FontSelector *priv,
                                       const ASS_FontFallbackCandidate *candidate)
{
    FT_Face face;
    if (candidate->stream.func) {
        face = ass_face_stream(priv->library, priv->ftlibrary,
                               candidate->path, &candidate->stream,
                               candidate->index);
    } else {
        face = ass_face_open(priv->library, priv->ftlibrary,
                             candidate->path, candidate->postscript_name,
                             candidate->index);
    }
    return face;
}

#define FALLBACK_MAX_OUTLINE_POINTS (1 << 14)
#define FALLBACK_MAX_OUTLINE_CONTOURS (1 << 14)
#define FALLBACK_MAX_LOCA_BYTES (16 << 20)

static bool validate_sfnt_structure(FT_Face face)
{
    if (!FT_IS_SFNT(face))
        return true;

    TT_Header *head = FT_Get_Sfnt_Table(face, FT_SFNT_HEAD);
    TT_MaxProfile *maxp = FT_Get_Sfnt_Table(face, FT_SFNT_MAXP);
    if (!head || !maxp || maxp->numGlyphs != face->num_glyphs)
        return false;

    FT_ULong loca_len = 0;
    FT_ULong glyf_len = 0;
    FT_Error error = FT_Load_Sfnt_Table(face, FT_MAKE_TAG('l', 'o', 'c', 'a'),
                                        0, NULL, &loca_len);
    if (error == FT_Err_Table_Missing)
        return true; // CFF/CFF2 outlines have no loca/glyf tables.
    if (error != FT_Err_Ok ||
        FT_Load_Sfnt_Table(face, FT_MAKE_TAG('g', 'l', 'y', 'f'),
                           0, NULL, &glyf_len) != FT_Err_Ok)
        return false;

    size_t entry_size = head->Index_To_Loc_Format ? 4 : 2;
    size_t entries = (size_t) maxp->numGlyphs + 1;
    if (entries > SIZE_MAX / entry_size ||
        entries * entry_size > loca_len ||
        loca_len > FALLBACK_MAX_LOCA_BYTES)
        return false;

    FT_Byte *loca = malloc(loca_len);
    if (!loca)
        return false;
    if (FT_Load_Sfnt_Table(face, FT_MAKE_TAG('l', 'o', 'c', 'a'),
                           0, loca, &loca_len) != FT_Err_Ok) {
        free(loca);
        return false;
    }

    uint64_t previous = 0;
    bool valid = true;
    for (size_t i = 0; i < entries; i++) {
        uint64_t offset;
        if (entry_size == 2) {
            const FT_Byte *raw = loca + i * 2;
            offset = ((uint64_t) raw[0] << 8 | raw[1]) * 2;
        } else {
            const FT_Byte *raw = loca + i * 4;
            offset = (uint64_t) raw[0] << 24 | (uint64_t) raw[1] << 16 |
                (uint64_t) raw[2] << 8 | raw[3];
        }
        if (offset < previous || offset > glyf_len) {
            valid = false;
            break;
        }
        previous = offset;
    }
    free(loca);
    return valid;
}

static ASS_FontSelectStatus validate_fallback_face(FT_Face face,
                                                   uint32_t code)
{
    static const FT_Int32 load_flags =
        FT_LOAD_NO_SCALE | FT_LOAD_NO_BITMAP | FT_LOAD_NO_HINTING |
        FT_LOAD_IGNORE_TRANSFORM | FT_LOAD_IGNORE_GLOBAL_ADVANCE_WIDTH;

    if (!face || !FT_IS_SCALABLE(face) || face->num_glyphs <= 0 ||
        !validate_sfnt_structure(face))
        return ASS_FONT_SELECT_INVALID_FONT;

    if (code == 0) {
        if (face->num_charmaps == 0 ||
            FT_Load_Glyph(face, 0, load_flags) != FT_Err_Ok)
            return ASS_FONT_SELECT_INVALID_FONT;

        // A base face is used for arbitrary text, so .notdef alone is not
        // enough to establish that its glyph table is usable. Probe a small,
        // evenly spread sample; per-codepoint candidates get the stronger
        // exact-glyph check below.
        FT_Long glyph_count = face->num_glyphs;
        FT_Long probes = FFMIN(glyph_count, 8);
        for (FT_Long i = 1; i <= probes; i++) {
            FT_UInt glyph = (FT_UInt) ((uint64_t) i * glyph_count /
                                       (probes + 1));
            if (FT_Load_Glyph(face, glyph, load_flags) != FT_Err_Ok)
                return ASS_FONT_SELECT_INVALID_FONT;
        }

        // Corrupt loca tables can make every glyph load as an empty outline
        // without returning an error. Require at least one printable cmap
        // entry to produce real geometry.
        int drawable = 0;
        FT_ULong charcode = 0;
        FT_UInt glyph = 0;
        charcode = FT_Get_First_Char(face, &glyph);
        for (int i = 0; charcode && i < 128; i++) {
            if (glyph && charcode > 0x20 && charcode <= 0x10FFFF) {
                if (FT_Load_Glyph(face, glyph, load_flags) == FT_Err_Ok &&
                    face->glyph->format == FT_GLYPH_FORMAT_OUTLINE &&
                    face->glyph->outline.n_points > 0) {
                    drawable++;
                    break;
                }
            }
            charcode = FT_Get_Next_Char(face, charcode, &glyph);
        }
        if (!drawable)
            return ASS_FONT_SELECT_INVALID_FONT;

        static const uint32_t common[] = {
            'A', '0', 0x00C0, 0x0100, 0x0410,
            0x05D0, 0x0627, 0x0905, 0x3042,
            0x4E2D, 0xAC00,
        };
        for (size_t i = 0; i < sizeof(common) / sizeof(common[0]); i++) {
            uint32_t mapped_code = ass_font_index_magic(face, common[i]);
            FT_UInt common_glyph = mapped_code ?
                FT_Get_Char_Index(face, mapped_code) : 0;
            if (common_glyph &&
                FT_Load_Glyph(face, common_glyph, load_flags) != FT_Err_Ok)
                return ASS_FONT_SELECT_INVALID_FONT;
        }
        return ASS_FONT_SELECT_OK;
    }

    if (face->num_charmaps == 0)
        return ASS_FONT_SELECT_NO_GLYPH;

    uint32_t mapped = ass_font_index_magic(face, code);
    FT_UInt glyph = mapped ? FT_Get_Char_Index(face, mapped) : 0;

    // Some fonts have a broken preferred cmap but usable alternates.
    if (!glyph) {
        for (int i = 0; i < face->num_charmaps; i++) {
            FT_Set_Charmap(face, face->charmaps[i]);
            mapped = ass_font_index_magic(face, code);
            glyph = mapped ? FT_Get_Char_Index(face, mapped) : 0;
            if (glyph)
                break;
        }
    }

    if (!glyph)
        return ASS_FONT_SELECT_NO_GLYPH;
    if (glyph >= (FT_UInt) face->num_glyphs ||
        FT_Load_Glyph(face, glyph, load_flags) != FT_Err_Ok)
        return ASS_FONT_SELECT_INVALID_FONT;

    FT_GlyphSlot slot = face->glyph;
    if (slot && slot->format == FT_GLYPH_FORMAT_OUTLINE &&
        slot->outline.n_points == 0 && slot->metrics.horiAdvance == 0)
        return ASS_FONT_SELECT_NO_GLYPH;
    if (slot && slot->format == FT_GLYPH_FORMAT_OUTLINE &&
        (slot->outline.n_points > FALLBACK_MAX_OUTLINE_POINTS ||
         slot->outline.n_contours > FALLBACK_MAX_OUTLINE_CONTOURS))
        return ASS_FONT_SELECT_INVALID_FONT;

    return ASS_FONT_SELECT_OK;
}

const char *ass_font_select_status_name(ASS_FontSelectStatus status)
{
    switch (status) {
    case ASS_FONT_SELECT_OK:
        return "ok";
    case ASS_FONT_SELECT_NO_FONT:
        return "no-font";
    case ASS_FONT_SELECT_NO_GLYPH:
        return "no-glyph";
    case ASS_FONT_SELECT_INVALID_FONT:
        return "invalid-font";
    case ASS_FONT_SELECT_TEXT_TOO_LONG:
        return "text-too-long";
    default:
        return "internal-error";
    }
}

ASS_FontSelectStatus ass_font_select_face(ASS_FontSelector *priv,
                                          const ASS_Font *font, uint32_t code,
                                          FT_Face *face, int *uid)
{
    if (!priv || !font || !face || !uid || !priv->fallback)
        return ASS_FONT_SELECT_INTERNAL_ERROR;
    *face = NULL;
    *uid = 0;

    const char *family = font->desc.family.str;
    ASS_FontFallbackKey key = {
        .family = family ? family : "",
        .bold = font->desc.bold,
        .italic = font->desc.italic,
        .codepoint = code,
    };
    ASS_FontSelectStatus status = ASS_FONT_SELECT_NO_FONT;
    ASS_FontSelectStatus last_failure = ASS_FONT_SELECT_OK;

    ass_font_fallback_lock(priv->fallback);
    for (int attempt = 0; attempt < 64; attempt++) {
        ASS_FontFallbackCandidate candidate = {0};
        bool cached = ass_font_fallback_get(priv->fallback, &key, &status,
                                            &candidate);
        if (cached && status != ASS_FONT_SELECT_OK) {
            last_failure = status;
            goto done;
        }

        if (cached &&
            ass_font_fallback_is_rejected(priv->fallback,
                                          candidate.uid, code)) {
            ass_font_fallback_candidate_done(&candidate);
            cached = false;
        }

        if (!cached) {
            if (!make_fallback_candidate(priv, font, code, &candidate,
                                         &status)) {
                last_failure = status;
                goto done;
            }
        }

        FT_Face opened = open_fallback_candidate(priv, &candidate);
        if (!opened) {
            ass_msg(priv->library, MSGL_WARN,
                    "font fallback rejected unreadable font: uid=%d family=%s "
                    "glyph=0x%X", candidate.uid, key.family, code);
            ass_font_fallback_reject(priv->fallback,
                                     candidate.uid, code);
            last_failure = ASS_FONT_SELECT_INVALID_FONT;
            ass_font_fallback_candidate_done(&candidate);
            continue;
        }

        ass_charmap_magic(priv->library, opened);
        status = validate_fallback_face(opened, code);
        if (status != ASS_FONT_SELECT_OK) {
            ass_msg(priv->library, MSGL_WARN,
                    "font fallback rejected candidate: uid=%d family=%s "
                    "glyph=0x%X reason=%s", candidate.uid, key.family, code,
                    ass_font_select_status_name(status));
            FT_Done_Face(opened);
            ass_font_fallback_reject(priv->fallback,
                                     candidate.uid, code);
            last_failure = status;
            ass_font_fallback_candidate_done(&candidate);
            continue;
        }

        ass_font_fallback_put(priv->fallback, &key, ASS_FONT_SELECT_OK,
                              &candidate);
        *face = opened;
        *uid = candidate.uid;
        ass_msg(priv->library, MSGL_INFO,
                "font fallback: family=%s glyph=0x%X -> uid=%d",
                key.family, code, candidate.uid);
        ass_font_fallback_candidate_done(&candidate);
        ass_font_fallback_unlock(priv->fallback);
        return ASS_FONT_SELECT_OK;
    }

    last_failure = ASS_FONT_SELECT_INTERNAL_ERROR;

done:
    if (last_failure == ASS_FONT_SELECT_OK)
        last_failure = status;
    ass_font_fallback_put(priv->fallback, &key, last_failure, NULL);
    ass_msg(priv->library, MSGL_ERR,
            "font fallback exhausted: family=%s glyph=0x%X reason=%s",
            key.family, code, ass_font_select_status_name(last_failure));
    ass_font_fallback_unlock(priv->fallback);
    return last_failure;
}


/**
 * \brief Process memory font.
 * \param priv private data
 * \param idx index of the processed font in priv->library->fontdata
 *
 * Builds a FontInfo with FreeType and some table reading.
*/
static void process_fontdata(ASS_FontProvider *priv, int idx)
{
    ASS_FontSelector *selector = priv->parent;
    ASS_Library *library = selector->library;

    int rc;
    const char *name = library->fontdata[idx].name;
    const char *data = library->fontdata[idx].data;
    int data_size = library->fontdata[idx].size;

    FT_Face face;
    int face_index, num_faces = 1;

    for (face_index = 0; face_index < num_faces; ++face_index) {
        ASS_FontProviderMetaData info;
        FontDataFT *ft;

        rc = FT_New_Memory_Face(selector->ftlibrary, (unsigned char *) data,
                                data_size, face_index, &face);
        if (rc) {
            ass_msg(library, MSGL_WARN, "Error opening memory font '%s'",
                   name);
            continue;
        }

        num_faces = face->num_faces;

        ass_charmap_magic(library, face);

        memset(&info, 0, sizeof(ASS_FontProviderMetaData));
        if (!get_font_info(selector->ftlibrary, face, NULL, &info)) {
            ass_msg(library, MSGL_WARN,
                    "Error getting metadata for embedded font '%s'", name);
            FT_Done_Face(face);
            continue;
        }

        ft = calloc(1, sizeof(FontDataFT));

        if (ft == NULL) {
            free_font_info(&info);
            FT_Done_Face(face);
            continue;
        }

        ft->lib  = library;
        ft->face = face;
        ft->idx  = idx;

        if (!ass_font_provider_add_font(priv, &info, NULL, face_index, ft)) {
            ass_msg(library, MSGL_WARN, "Failed to add embedded font '%s'",
                    name);
        }

        free_font_info(&info);
    }
}

/**
 * \brief Create font provider for embedded fonts. This parses the fonts known
 * to the current ASS_Library and adds them to the selector.
 * \param selector font selector
 * \return font provider
 */
static ASS_FontProvider *
ass_embedded_fonts_add_provider(ASS_FontSelector *selector, size_t *num_emfonts)
{
    ASS_FontProvider *priv = ass_font_provider_new(selector, &ft_funcs, NULL);
    if (priv == NULL)
        return NULL;

    ASS_Library *lib = selector->library;

    if (lib->fonts_dir && lib->fonts_dir[0]) {
        load_fonts_from_dir(lib, lib->fonts_dir);
    }

    for (size_t i = 0; i < lib->num_fontdata; i++)
        process_fontdata(priv, i);
    *num_emfonts = lib->num_fontdata;

    return priv;
}

struct font_constructors {
    ASS_DefaultFontProvider id;
    ASS_FontProvider *(*constructor)(ASS_Library *, ASS_FontSelector *,
                                     const char *, FT_Library);
    const char *name;
};

struct font_constructors font_constructors[] = {
#ifdef CONFIG_CORETEXT
    { ASS_FONTPROVIDER_CORETEXT,        &ass_coretext_add_provider,     "coretext"},
#endif
#ifdef CONFIG_DIRECTWRITE
    { ASS_FONTPROVIDER_DIRECTWRITE,     &ass_directwrite_add_provider,  "directwrite"
#if ASS_WINAPI_DESKTOP
        " (with GDI)"
#else
        " (without GDI)"
#endif
    },
#endif
#ifdef CONFIG_FONTCONFIG
    { ASS_FONTPROVIDER_FONTCONFIG,      &ass_fontconfig_add_provider,   "fontconfig"},
#endif
    { ASS_FONTPROVIDER_NONE, NULL, NULL },
};

/**
 * \brief Init font selector.
 * \param library libass library object
 * \param ftlibrary freetype library object
 * \param family default font family
 * \param path default font path
 * \return newly created font selector
 */
ASS_FontSelector *
ass_fontselect_init(ASS_Library *library, FT_Library ftlibrary, size_t *num_emfonts,
                    const char *family, const char *path, const char *config,
                    ASS_DefaultFontProvider dfp)
{
    ASS_FontSelector *priv = calloc(1, sizeof(ASS_FontSelector));
    if (priv == NULL)
        return NULL;

    priv->library = library;
    priv->ftlibrary = ftlibrary;
    priv->uid = 1;
    priv->fallback = ass_font_fallback_cache_new(0, 0);
    if (priv->fallback == NULL)
        goto fail;
    priv->family_default = family ? strdup(family) : NULL;
    priv->path_default = path ? strdup(path) : NULL;
    priv->index_default = 0;

    if (family && !priv->family_default)
        goto fail;
    if (path && !priv->path_default)
        goto fail;

    priv->embedded_provider = ass_embedded_fonts_add_provider(priv, num_emfonts);

    if (priv->embedded_provider == NULL) {
        ass_msg(library, MSGL_WARN, "failed to create embedded font provider");
        goto fail;
    }

    if (dfp >= ASS_FONTPROVIDER_AUTODETECT) {
        for (int i = 0; font_constructors[i].constructor; i++ )
            if (dfp == font_constructors[i].id ||
                dfp == ASS_FONTPROVIDER_AUTODETECT) {
                priv->default_provider =
                    font_constructors[i].constructor(library, priv,
                                                     config, ftlibrary);
                if (priv->default_provider) {
                    ass_msg(library, MSGL_INFO, "Using font provider %s",
                            font_constructors[i].name);
                    break;
                }
            }

        if (!priv->default_provider)
            ass_msg(library, MSGL_WARN, "can't find selected font provider");

    }

    return priv;

fail:
    if (priv->default_provider)
        ass_font_provider_free(priv->default_provider);
    if (priv->embedded_provider)
        ass_font_provider_free(priv->embedded_provider);

    free(priv->family_default);
    free(priv->path_default);
    ass_font_fallback_cache_free(priv->fallback);

    free(priv);

    return NULL;
}

void ass_get_available_font_providers(ASS_Library *priv,
                                      ASS_DefaultFontProvider **providers,
                                      size_t *size)
{
    size_t offset = 2;

    *size = offset;
    for (int i = 0; font_constructors[i].constructor; i++)
        (*size)++;

    *providers = calloc(*size, sizeof(ASS_DefaultFontProvider));

    if (*providers == NULL) {
        *size = (size_t)-1;
        return;
    }

    (*providers)[0] = ASS_FONTPROVIDER_NONE;
    (*providers)[1] = ASS_FONTPROVIDER_AUTODETECT;

    for (int i = offset; i < *size; i++)
        (*providers)[i] = font_constructors[i-offset].id;
}

/**
 * \brief Free font selector and release associated data
 * \param the font selector
 */
void ass_fontselect_free(ASS_FontSelector *priv)
{
    if (priv->default_provider)
        ass_font_provider_free(priv->default_provider);
    if (priv->embedded_provider)
        ass_font_provider_free(priv->embedded_provider);

    free(priv->font_infos);
    free(priv->path_default);
    free(priv->family_default);
    ass_font_fallback_cache_free(priv->fallback);

    free(priv);
}

void ass_map_font(const ASS_FontMapping *map, int len, const char *name,
                  ASS_FontProviderMetaData *meta)
{
    for (int i = 0; i < len; i++) {
        if (ass_strcasecmp(map[i].from, name) == 0) {
            meta->fullnames = calloc(1, sizeof(char *));
            if (meta->fullnames) {
                meta->fullnames[0] = strdup(map[i].to);
                if (meta->fullnames[0])
                    meta->n_fullname = 1;
            }
            return;
        }
    }
}

size_t ass_update_embedded_fonts(ASS_FontSelector *selector, size_t num_loaded)
{
    if (!selector->embedded_provider)
        return num_loaded;

    size_t num_fontdata = selector->library->num_fontdata;
    for (size_t i = num_loaded; i < num_fontdata; i++)
        process_fontdata(selector->embedded_provider, i);
    return num_fontdata;
}
