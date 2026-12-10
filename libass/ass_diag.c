#include "config.h"
#include "ass_compat.h"

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ass_diag.h"
#include "ass_utils.h"

#if defined(_MSC_VER)
#include <intrin.h>
#endif

#define RECORD_SIZE ASS_DIAG_RECORD_SIZE
#define MAC_SIZE 32
#define RECORD_MAC_OFFSET (RECORD_SIZE - MAC_SIZE)
#define TEXT_HASH_LIMIT (1024 * 1024)
#define TRACK_SAMPLE_MAX 4096

enum {
    OFF_MAGIC = 0,
    OFF_VERSION = 4,
    OFF_FLAGS = 6,
    OFF_SEQUENCE = 8,
    OFF_FRAME_TIME = 16,
    OFF_EVENT_START = 24,
    OFF_EVENT_DURATION = 32,
    OFF_SYNC_OFFSET = 40,
    OFF_TRACK_HASH = 48,
    OFF_EVENT_INDEX = 56,
    OFF_READ_ORDER = 60,
    OFF_LAYER = 64,
    OFF_STYLE = 68,
    OFF_TRACK_EVENTS = 72,
    OFF_ACTIVE_EVENTS = 76,
    OFF_REASON = 80,
    OFF_TEXT_LENGTH = 84,
    OFF_TRACK_NAME_LENGTH = 88,
    OFF_KEY_ID = 92,
    OFF_TEXT_HASH = 96,
    OFF_TRACK_NAME = 112,
    OFF_TEXT_PREVIEW = 160,
};

enum {
    RECORD_MAGIC = 0x41534452,
    RECORD_VERSION = 1,
    RECORD_FLAG_AUTHENTICATED = 1,
};

struct ass_diag_log {
    unsigned char *records;
    size_t max_records;
    size_t count;
    uint64_t next_sequence;
    uint64_t export_sequence;
    uint64_t dropped_records;
    uint64_t rejected_records;
    uint64_t rejected_reports;
    uint64_t exported_records;
    uint64_t exported_bytes;
    uint64_t rate_limited_exports;

    size_t report_budget_bytes;
    uint32_t report_interval_ms;
    long long window_start_ms;
    size_t window_used_bytes;
    bool window_active;

    unsigned char key[ASS_DIAG_MAX_KEY_BYTES];
    size_t key_len;
    uint32_t key_id;

    volatile int lock;
};

static void diag_lock(ASS_DiagLog *log)
{
#if defined(__GNUC__) || defined(__clang__)
    while (__atomic_test_and_set(&log->lock, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&log->lock, __ATOMIC_RELAXED))
            ;
    }
#elif defined(_MSC_VER)
    while (_InterlockedCompareExchange((volatile long *) &log->lock, 1, 0))
        ;
#else
    log->lock = 1;
#endif
}

static void diag_unlock(ASS_DiagLog *log)
{
#if defined(__GNUC__) || defined(__clang__)
    __atomic_clear(&log->lock, __ATOMIC_RELEASE);
#elif defined(_MSC_VER)
    _InterlockedExchange((volatile long *) &log->lock, 0);
#else
    log->lock = 0;
#endif
}

static void secure_zero(void *ptr, size_t len)
{
    volatile unsigned char *p = ptr;
    while (len--)
        *p++ = 0;
}

static uint32_t rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32 - n));
}

typedef struct {
    uint32_t state[8];
    uint64_t length;
    unsigned char block[64];
    size_t used;
} Sha256;

static const uint32_t sha256_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
    0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
    0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static void sha256_init(Sha256 *ctx)
{
    ctx->state[0] = 0x6a09e667;
    ctx->state[1] = 0xbb67ae85;
    ctx->state[2] = 0x3c6ef372;
    ctx->state[3] = 0xa54ff53a;
    ctx->state[4] = 0x510e527f;
    ctx->state[5] = 0x9b05688c;
    ctx->state[6] = 0x1f83d9ab;
    ctx->state[7] = 0x5be0cd19;
    ctx->length = 0;
    ctx->used = 0;
}

static void sha256_block(Sha256 *ctx, const unsigned char *block)
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = (uint32_t) block[i * 4] << 24 |
               (uint32_t) block[i * 4 + 1] << 16 |
               (uint32_t) block[i * 4 + 2] << 8 |
               (uint32_t) block[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^
                      (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^
                      (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = ctx->state[0];
    uint32_t b = ctx->state[1];
    uint32_t c = ctx->state[2];
    uint32_t d = ctx->state[3];
    uint32_t e = ctx->state[4];
    uint32_t f = ctx->state[5];
    uint32_t g = ctx->state[6];
    uint32_t h = ctx->state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + sha256_k[i] + w[i];
        uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha256_update(Sha256 *ctx, const void *data, size_t len)
{
    const unsigned char *p = data;
    ctx->length += len;

    if (ctx->used) {
        size_t take = FFMIN(len, 64 - ctx->used);
        memcpy(ctx->block + ctx->used, p, take);
        ctx->used += take;
        p += take;
        len -= take;
        if (ctx->used == 64) {
            sha256_block(ctx, ctx->block);
            ctx->used = 0;
        }
    }

    while (len >= 64) {
        sha256_block(ctx, p);
        p += 64;
        len -= 64;
    }

    if (len) {
        memcpy(ctx->block, p, len);
        ctx->used = len;
    }
}

static void sha256_final(Sha256 *ctx, unsigned char out[32])
{
    uint64_t bits = ctx->length * 8;
    ctx->block[ctx->used++] = 0x80;
    if (ctx->used > 56) {
        memset(ctx->block + ctx->used, 0, 64 - ctx->used);
        sha256_block(ctx, ctx->block);
        ctx->used = 0;
    }
    memset(ctx->block + ctx->used, 0, 56 - ctx->used);
    for (int i = 0; i < 8; i++)
        ctx->block[56 + i] = (unsigned char) (bits >> (56 - i * 8));
    sha256_block(ctx, ctx->block);

    for (int i = 0; i < 8; i++) {
        out[i * 4] = (unsigned char) (ctx->state[i] >> 24);
        out[i * 4 + 1] = (unsigned char) (ctx->state[i] >> 16);
        out[i * 4 + 2] = (unsigned char) (ctx->state[i] >> 8);
        out[i * 4 + 3] = (unsigned char) ctx->state[i];
    }
}

static void sha256(const void *data, size_t len, unsigned char out[32])
{
    Sha256 ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, out);
}

static void hmac_sha256(const unsigned char *key, size_t key_len,
                        const void *data, size_t data_len,
                        unsigned char out[32])
{
    unsigned char key_block[64];
    unsigned char inner[64];
    unsigned char outer[64];
    unsigned char key_hash[32];
    unsigned char inner_hash[32];

    memset(key_block, 0, sizeof(key_block));
    if (key_len > sizeof(key_block)) {
        sha256(key, key_len, key_hash);
        memcpy(key_block, key_hash, sizeof(key_hash));
        secure_zero(key_hash, sizeof(key_hash));
    } else {
        memcpy(key_block, key, key_len);
    }

    for (int i = 0; i < 64; i++) {
        inner[i] = key_block[i] ^ 0x36;
        outer[i] = key_block[i] ^ 0x5c;
    }

    Sha256 ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, inner, sizeof(inner));
    sha256_update(&ctx, data, data_len);
    sha256_final(&ctx, inner_hash);

    sha256_init(&ctx);
    sha256_update(&ctx, outer, sizeof(outer));
    sha256_update(&ctx, inner_hash, sizeof(inner_hash));
    sha256_final(&ctx, out);

    secure_zero(key_block, sizeof(key_block));
    secure_zero(inner, sizeof(inner));
    secure_zero(outer, sizeof(outer));
    secure_zero(inner_hash, sizeof(inner_hash));
}

static int constant_time_equal(const unsigned char *a,
                               const unsigned char *b, size_t len)
{
    unsigned char diff = 0;
    for (size_t i = 0; i < len; i++)
        diff |= a[i] ^ b[i];
    return diff == 0;
}

static void put_u16(unsigned char *p, uint16_t value)
{
    p[0] = (unsigned char) value;
    p[1] = (unsigned char) (value >> 8);
}

static void put_u32(unsigned char *p, uint32_t value)
{
    for (int i = 0; i < 4; i++)
        p[i] = (unsigned char) (value >> (i * 8));
}

static void put_u64(unsigned char *p, uint64_t value)
{
    for (int i = 0; i < 8; i++)
        p[i] = (unsigned char) (value >> (i * 8));
}

static uint16_t get_u16(const unsigned char *p)
{
    return (uint16_t) p[0] | (uint16_t) p[1] << 8;
}

static uint32_t get_u32(const unsigned char *p)
{
    return (uint32_t) p[0] |
           (uint32_t) p[1] << 8 |
           (uint32_t) p[2] << 16 |
           (uint32_t) p[3] << 24;
}

static uint64_t get_u64(const unsigned char *p)
{
    uint64_t value = 0;
    for (int i = 7; i >= 0; i--)
        value = (value << 8) | p[i];
    return value;
}

static int64_t saturated_subtract(int64_t a, int64_t b)
{
    if (b < 0 && a > INT64_MAX + b)
        return INT64_MAX;
    if (b > 0 && a < INT64_MIN + b)
        return INT64_MIN;
    return a - b;
}

static int64_t saturated_add(int64_t a, int64_t b)
{
    if (b > 0 && a > INT64_MAX - b)
        return INT64_MAX;
    if (b < 0 && a < INT64_MIN - b)
        return INT64_MIN;
    return a + b;
}

static uint64_t unsigned_distance(int64_t a, int64_t b)
{
    if (a >= b) {
        if (b < 0 && a > INT64_MAX + b)
            return UINT64_MAX;
        return (uint64_t) (a - b);
    }
    if (a < 0 && b > INT64_MAX + a)
        return UINT64_MAX;
    return (uint64_t) (b - a);
}

static bool event_is_active(const ASS_Event *event, int64_t now)
{
    if (event->Duration <= 0 || now < event->Start)
        return false;
    if (event->Start > INT64_MAX - event->Duration)
        return true;
    return now < event->Start + event->Duration;
}

static int64_t event_end(const ASS_Event *event)
{
    return saturated_add(event->Start, event->Duration);
}

static uint32_t select_event(const ASS_Track *track, int64_t now,
                             int explicit_index, uint32_t *active_count)
{
    uint32_t count = 0;
    int candidate = -1;
    bool have_active = false;

    for (int i = 0; i < track->n_events; i++) {
        const ASS_Event *event = track->events + i;
        if (event_is_active(event, now)) {
            if (count != UINT32_MAX)
                count++;
            if (!have_active || event->Start > track->events[candidate].Start ||
                (event->Start == track->events[candidate].Start && i < candidate)) {
                candidate = i;
                have_active = true;
            }
        }
    }

    *active_count = count;
    if (explicit_index >= 0)
        return (uint32_t) explicit_index;
    if (have_active) {
        return (uint32_t) candidate;
    }

    uint64_t best = UINT64_MAX;
    candidate = -1;
    for (int i = 0; i < track->n_events; i++) {
        const ASS_Event *event = track->events + i;
        uint64_t start_distance = unsigned_distance(now, event->Start);
        uint64_t end_distance = unsigned_distance(now, event_end(event));
        uint64_t current = FFMIN(start_distance, end_distance);
        if (current < best) {
            best = current;
            candidate = i;
        }
    }
    return candidate < 0 ? UINT32_MAX : (uint32_t) candidate;
}

static void hash_u64(uint64_t *hash, uint64_t value)
{
    *hash ^= value;
    *hash *= UINT64_C(1099511628211);
}

static void hash_bytes(uint64_t *hash, const void *data, size_t len)
{
    const unsigned char *p = data;
    for (size_t i = 0; i < len; i++) {
        *hash ^= p[i];
        *hash *= UINT64_C(1099511628211);
    }
}

static uint64_t track_fingerprint(const ASS_Track *track)
{
    uint64_t hash = UINT64_C(14695981039346656037);
    if (track->name)
        hash_bytes(&hash, track->name, strlen(track->name));
    hash_u64(&hash, track->track_type);
    hash_u64(&hash, track->PlayResX);
    hash_u64(&hash, track->PlayResY);
    hash_u64(&hash, track->n_events);

    int stride = track->n_events > TRACK_SAMPLE_MAX ?
                 track->n_events / TRACK_SAMPLE_MAX : 1;
    for (int i = 0; i < track->n_events; i += stride) {
        const ASS_Event *event = track->events + i;
        hash_u64(&hash, event->ReadOrder);
        hash_u64(&hash, event->Start);
        hash_u64(&hash, event->Duration);
        hash_u64(&hash, event->Layer);
        hash_u64(&hash, event->Style);
    }
    if (track->n_events > 0) {
        const ASS_Event *event = track->events + track->n_events - 1;
        hash_u64(&hash, event->ReadOrder);
        hash_u64(&hash, event->Start);
        hash_u64(&hash, event->Duration);
    }
    return hash;
}

static int record_structure_valid(const unsigned char *record, size_t size)
{
    if (!record || size != RECORD_SIZE)
        return 0;
    if (get_u32(record + OFF_MAGIC) != RECORD_MAGIC ||
        get_u16(record + OFF_VERSION) != RECORD_VERSION)
        return 0;
    return 1;
}

static void record_set_mac(const ASS_DiagLog *log, unsigned char *record)
{
    hmac_sha256(log->key, log->key_len, record, RECORD_MAC_OFFSET,
                record + RECORD_MAC_OFFSET);
}

static int record_verify_with_key(const unsigned char *record, size_t size,
                                  const unsigned char *key, size_t key_len)
{
    if (!record_structure_valid(record, size) || !key || key_len < 1)
        return 0;

    unsigned char mac[32];
    hmac_sha256(key, key_len, record, RECORD_MAC_OFFSET, mac);
    int valid = constant_time_equal(mac, record + RECORD_MAC_OFFSET, sizeof(mac));
    return valid;
}

int ass_diag_verify(const unsigned char *record, size_t size,
                    const unsigned char *key, size_t key_len)
{
    return record_verify_with_key(record, size, key, key_len);
}

int ass_diag_parse(const unsigned char *record, size_t size,
                   ASS_DiagRecord *record_out)
{
    if (!record_out || !record_structure_valid(record, size))
        return 0;

    memset(record_out, 0, sizeof(*record_out));
    record_out->sequence = get_u64(record + OFF_SEQUENCE);
    record_out->frame_time_ms = (int64_t) get_u64(record + OFF_FRAME_TIME);
    record_out->event_start_ms = (int64_t) get_u64(record + OFF_EVENT_START);
    record_out->event_duration_ms =
        (int64_t) get_u64(record + OFF_EVENT_DURATION);
    record_out->sync_offset_ms = (int64_t) get_u64(record + OFF_SYNC_OFFSET);
    record_out->track_hash = get_u64(record + OFF_TRACK_HASH);
    record_out->event_index = get_u32(record + OFF_EVENT_INDEX);
    record_out->read_order = get_u32(record + OFF_READ_ORDER);
    record_out->layer = (int32_t) get_u32(record + OFF_LAYER);
    record_out->style = (int32_t) get_u32(record + OFF_STYLE);
    record_out->track_event_count = get_u32(record + OFF_TRACK_EVENTS);
    record_out->active_event_count = get_u32(record + OFF_ACTIVE_EVENTS);
    record_out->reason = (ASS_DiagReason) get_u32(record + OFF_REASON);
    record_out->text_length = get_u32(record + OFF_TEXT_LENGTH);
    record_out->track_name_length =
        get_u32(record + OFF_TRACK_NAME_LENGTH);
    record_out->key_id = get_u32(record + OFF_KEY_ID);
    memcpy(record_out->text_hash, record + OFF_TEXT_HASH,
           sizeof(record_out->text_hash));

    uint32_t name_len = FFMIN(record_out->track_name_length,
                              ASS_DIAG_TRACK_NAME_MAX);
    memcpy(record_out->track_name, record + OFF_TRACK_NAME, name_len);
    record_out->track_name[name_len] = '\0';

    uint32_t text_len = FFMIN(record_out->text_length,
                              ASS_DIAG_TEXT_PREVIEW_MAX);
    memcpy(record_out->text_preview, record + OFF_TEXT_PREVIEW, text_len);
    record_out->text_preview[text_len] = '\0';

    return 1;
}

static void record_fill(const ASS_Track *track, int event_index,
                        uint32_t active_count, ASS_DiagReason reason,
                        int64_t frame_time, int64_t sync_offset,
                        uint32_t key_id, uint64_t sequence,
                        unsigned char *record)
{
    memset(record, 0, RECORD_SIZE);
    put_u32(record + OFF_MAGIC, RECORD_MAGIC);
    put_u16(record + OFF_VERSION, RECORD_VERSION);
    put_u16(record + OFF_FLAGS, RECORD_FLAG_AUTHENTICATED);
    put_u64(record + OFF_SEQUENCE, sequence);
    put_u64(record + OFF_KEY_ID, key_id);
    put_u32(record + OFF_ACTIVE_EVENTS, active_count);
    put_u32(record + OFF_TRACK_EVENTS,
            track->n_events > 0 ? (uint32_t) FFMIN(track->n_events, UINT32_MAX) : 0);
    put_u32(record + OFF_REASON, reason);
    put_u64(record + OFF_TRACK_HASH, track_fingerprint(track));

    const char *track_name = track->name ? track->name : "";
    size_t track_name_len = strlen(track_name);
    put_u32(record + OFF_TRACK_NAME_LENGTH,
            track_name_len > UINT32_MAX ? UINT32_MAX : (uint32_t) track_name_len);
    memcpy(record + OFF_TRACK_NAME, track_name,
           FFMIN(track_name_len, ASS_DIAG_TRACK_NAME_MAX));

    if (event_index >= 0 && event_index < track->n_events) {
        const ASS_Event *event = track->events + event_index;
        const char *text = event->Text ? event->Text : "";
        size_t text_len = strlen(text);
        size_t hash_len = FFMIN(text_len, TEXT_HASH_LIMIT);
        unsigned char digest[32];
        sha256(text, hash_len, digest);
        memcpy(record + OFF_TEXT_HASH, digest, ASS_DIAG_TEXT_HASH_SIZE);
        secure_zero(digest, sizeof(digest));

        put_u32(record + OFF_EVENT_INDEX, (uint32_t) event_index);
        put_u32(record + OFF_READ_ORDER,
                event->ReadOrder >= 0 ? (uint32_t) event->ReadOrder : 0);
        put_u32(record + OFF_LAYER, (uint32_t) event->Layer);
        put_u32(record + OFF_STYLE, (uint32_t) event->Style);
        put_u64(record + OFF_EVENT_START, (uint64_t) event->Start);
        put_u64(record + OFF_EVENT_DURATION, (uint64_t) event->Duration);
        put_u32(record + OFF_TEXT_LENGTH,
                text_len > UINT32_MAX ? UINT32_MAX : (uint32_t) text_len);

        int64_t offset = sync_offset == ASS_DIAG_OFFSET_UNKNOWN ?
                         saturated_subtract(frame_time, event->Start) :
                         sync_offset;
        put_u64(record + OFF_SYNC_OFFSET, (uint64_t) offset);
        memcpy(record + OFF_TEXT_PREVIEW, text,
               FFMIN(text_len, ASS_DIAG_TEXT_PREVIEW_MAX));
    } else {
        put_u32(record + OFF_EVENT_INDEX, UINT32_MAX);
        put_u32(record + OFF_READ_ORDER, 0);
        put_u64(record + OFF_EVENT_START, 0);
        put_u64(record + OFF_EVENT_DURATION, 0);
        put_u64(record + OFF_SYNC_OFFSET,
                sync_offset == ASS_DIAG_OFFSET_UNKNOWN ? 0 : (uint64_t) sync_offset);
    }
    put_u64(record + OFF_FRAME_TIME, (uint64_t) frame_time);
}

static ASS_DiagLog *ass_diag_log_new(const ASS_DiagConfig *config)
{
    if (!config || !config->key ||
        config->key_len < ASS_DIAG_MIN_KEY_BYTES ||
        config->key_len > ASS_DIAG_MAX_KEY_BYTES)
        return NULL;

    size_t max_bytes = config->max_bytes ?
                       config->max_bytes : ASS_DIAG_DEFAULT_MAX_BYTES;
    max_bytes = FFMIN(max_bytes, ASS_DIAG_MAX_BYTES);
    if (max_bytes < RECORD_SIZE)
        return NULL;

    size_t budget = config->report_budget_bytes ?
                    config->report_budget_bytes :
                    ASS_DIAG_DEFAULT_REPORT_BUDGET;
    budget = FFMIN(budget, max_bytes);
    if (budget < RECORD_SIZE)
        return NULL;

    ASS_DiagLog *log = calloc(1, sizeof(*log));
    if (!log)
        return NULL;

    log->max_records = max_bytes / RECORD_SIZE;
    log->records = calloc(log->max_records, RECORD_SIZE);
    if (!log->records) {
        free(log);
        return NULL;
    }

    log->next_sequence = 1;
    log->export_sequence = 1;
    log->report_budget_bytes = budget;
    log->report_interval_ms = config->report_interval_ms ?
                              config->report_interval_ms : 1000;
    log->key_id = config->key_id;
    log->key_len = config->key_len;
    memcpy(log->key, config->key, config->key_len);
    return log;
}

static void ass_diag_log_free(ASS_DiagLog *log)
{
    if (!log)
        return;
    secure_zero(log->key, sizeof(log->key));
    free(log->records);
    secure_zero(log, sizeof(*log));
    free(log);
}

void ass_diag_renderer_done(ASS_Renderer *priv)
{
    if (!priv)
        return;
    ass_diag_log_free(ass_renderer_diag_swap(priv, NULL));
}

int ass_diag_enable(ASS_Renderer *priv, const ASS_DiagConfig *config)
{
    if (!priv)
        return -1;
    ASS_DiagLog *log = ass_diag_log_new(config);
    if (!log)
        return -1;
    ASS_DiagLog *old = ass_renderer_diag_swap(priv, log);
    ass_diag_log_free(old);
    return 0;
}

void ass_diag_disable(ASS_Renderer *priv)
{
    if (!priv)
        return;
    ASS_DiagLog *old = ass_renderer_diag_swap(priv, NULL);
    ass_diag_log_free(old);
}

int ass_diag_report(ASS_Renderer *priv, ASS_Track *track,
                    ASS_DiagReason reason, long long frame_time_ms,
                    long long sync_offset_ms, int event_index)
{
    ASS_DiagLog *log = ass_renderer_diag_get(priv);
    if (!log)
        return -1;

    if (!track || track->n_events < 0 || event_index < -1 ||
        event_index >= track->n_events) {
        diag_lock(log);
        log->rejected_reports++;
        diag_unlock(log);
        return -1;
    }

    uint32_t active_count = 0;
    uint32_t selected = select_event(track, frame_time_ms, event_index,
                                     &active_count);
    int selected_index = selected == UINT32_MAX ? -1 : (int) selected;

    diag_lock(log);
    uint64_t sequence = log->next_sequence++;
    if (log->count == log->max_records) {
        log->dropped_records++;
        uint64_t oldest = log->next_sequence - log->max_records;
        if (log->export_sequence < oldest)
            log->export_sequence = oldest;
    } else
        log->count++;

    size_t slot = (size_t) ((sequence - 1) % log->max_records);
    unsigned char *record = log->records + slot * RECORD_SIZE;
    record_fill(track, selected_index, active_count, reason, frame_time_ms,
                sync_offset_ms, log->key_id, sequence, record);
    record_set_mac(log, record);
    diag_unlock(log);

    return 0;
}

static void reset_export_window(ASS_DiagLog *log, long long wall_time_ms)
{
    if (!log->window_active) {
        log->window_start_ms = wall_time_ms;
        log->window_used_bytes = 0;
        log->window_active = true;
    } else if (wall_time_ms >= log->window_start_ms &&
               (uint64_t) wall_time_ms - (uint64_t) log->window_start_ms >=
               log->report_interval_ms) {
        log->window_start_ms = wall_time_ms;
        log->window_used_bytes = 0;
    }
}

size_t ass_diag_export(ASS_Renderer *priv, long long wall_time_ms,
                       size_t max_bytes, unsigned char *out,
                       size_t out_capacity)
{
    ASS_DiagLog *log = ass_renderer_diag_get(priv);
    if (!log || !out || !out_capacity)
        return 0;

    size_t written = 0;

    diag_lock(log);
    reset_export_window(log, wall_time_ms);

    size_t allowed = log->report_budget_bytes - log->window_used_bytes;
    allowed = FFMIN(allowed, max_bytes);
    allowed = FFMIN(allowed, out_capacity);
    allowed -= allowed % RECORD_SIZE;

    size_t max_records = allowed / RECORD_SIZE;
    if (!max_records) {
        if (log->export_sequence < log->next_sequence)
            log->rate_limited_exports++;
        diag_unlock(log);
        return 0;
    }

    uint64_t oldest = log->next_sequence - log->count;
    if (log->export_sequence < oldest)
        log->export_sequence = oldest;
    uint64_t sequence = log->export_sequence;

    size_t consumed_records = 0;
    while (sequence < log->next_sequence &&
           consumed_records < max_records) {
        size_t slot = (size_t) ((sequence - 1) % log->max_records);
        const unsigned char *record = log->records + slot * RECORD_SIZE;
        consumed_records++;
        if (!record_verify_with_key(record, RECORD_SIZE,
                                    log->key, log->key_len)) {
            log->rejected_records++;
            sequence++;
            continue;
        }

        memcpy(out + written, record, RECORD_SIZE);
        written += RECORD_SIZE;
        sequence++;
    }

    log->export_sequence = sequence;
    log->window_used_bytes += written;
    log->exported_records += written / RECORD_SIZE;
    log->exported_bytes += written;
    diag_unlock(log);

    return written;
}

int ass_diag_get_stats(ASS_Renderer *priv, ASS_DiagStats *stats)
{
    ASS_DiagLog *log = ass_renderer_diag_get(priv);
    if (!log || !stats)
        return -1;

    diag_lock(log);
    memset(stats, 0, sizeof(*stats));
    stats->stored_bytes = log->count * RECORD_SIZE;
    stats->stored_records = log->count;
    uint64_t oldest = log->next_sequence - log->count;
    stats->pending_records = log->export_sequence < oldest ?
                             (size_t) log->count :
                             (size_t) (log->next_sequence - log->export_sequence);
    stats->dropped_records = log->dropped_records;
    stats->rejected_records = log->rejected_records;
    stats->rejected_reports = log->rejected_reports;
    stats->exported_records = log->exported_records;
    stats->exported_bytes = log->exported_bytes;
    stats->rate_limited_exports = log->rate_limited_exports;
    diag_unlock(log);
    return 0;
}
