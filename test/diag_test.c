#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../libass/ass.h"

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "check failed at %s:%d: %s\n", \
                __FILE__, __LINE__, #cond); \
        return 1; \
    } \
} while (0)

static int add_event(ASS_Track *track, int64_t start, int64_t duration,
                     const char *text)
{
    int index = ass_alloc_event(track);
    if (index < 0)
        return -1;
    ASS_Event *event = track->events + index;
    event->Start = start;
    event->Duration = duration;
    event->ReadOrder = index;
    event->Text = strdup(text);
    return event->Text ? index : -1;
}

static int known_hmac_vector(void)
{
    static unsigned char record[ASS_DIAG_RECORD_SIZE] = {
        0x52, 0x44, 0x53, 0x41, 0x01, 0x00, 0x01, 0x00,
    };
    static const unsigned char expected_mac[32] = {
        0x24, 0x87, 0x8c, 0x37, 0x65, 0x63, 0xf2, 0x11,
        0xbc, 0xc2, 0xc0, 0x17, 0xb3, 0x07, 0xc1, 0xba,
        0xaa, 0x10, 0xc3, 0x33, 0x54, 0x7d, 0x71, 0x20,
        0xa3, 0x8a, 0xbf, 0xd7, 0xec, 0xf3, 0xca, 0x37,
    };
    unsigned char key[32];
    for (int i = 0; i < 32; i++)
        key[i] = i;

    memcpy(record + ASS_DIAG_RECORD_SIZE - 32, expected_mac, 32);
    CHECK(ass_diag_verify(record, sizeof(record), key, sizeof(key)));
    record[ASS_DIAG_RECORD_SIZE - 1] ^= 1;
    CHECK(!ass_diag_verify(record, sizeof(record), key, sizeof(key)));
    return 0;
}

static int diagnostic_tests(void)
{
    unsigned char key[32];
    for (int i = 0; i < 32; i++)
        key[i] = (unsigned char) (i * 7 + 3);

    ASS_Library *library = ass_library_init();
    CHECK(library);
    ASS_Renderer *renderer = ass_renderer_init(library);
    CHECK(renderer);
    ASS_Track *track = ass_new_track(library);
    CHECK(track);
    track->name = strdup("show.ass");
    CHECK(track->name);

    CHECK(add_event(track, 1000, 1000, "Hello") == 0);
    CHECK(add_event(track, 3000, 1000, "World") == 1);

    ASS_DiagConfig config = {
        .max_bytes = ASS_DIAG_RECORD_SIZE * 8,
        .report_budget_bytes = ASS_DIAG_RECORD_SIZE * 2,
        .report_interval_ms = 1000,
        .key_id = 7,
        .key = key,
        .key_len = sizeof(key),
    };
    ASS_DiagConfig invalid = config;
    invalid.key = NULL;
    CHECK(ass_diag_enable(renderer, &invalid) == -1);
    invalid.key = key;
    invalid.key_len = ASS_DIAG_MIN_KEY_BYTES - 1;
    CHECK(ass_diag_enable(renderer, &invalid) == -1);
    invalid.key_len = sizeof(key);
    invalid.max_bytes = ASS_DIAG_RECORD_SIZE - 1;
    CHECK(ass_diag_enable(renderer, &invalid) == -1);
    invalid.max_bytes = ASS_DIAG_RECORD_SIZE;
    invalid.report_budget_bytes = ASS_DIAG_RECORD_SIZE - 1;
    CHECK(ass_diag_enable(renderer, &invalid) == -1);

    CHECK(ass_diag_enable(renderer, &config) == 0);
    CHECK(ass_diag_report(renderer, track, ASS_DIAG_REASON_DESYNC,
                          3200, ASS_DIAG_OFFSET_UNKNOWN, -1) == 0);
    CHECK(ass_diag_report(renderer, track, ASS_DIAG_REASON_OTHER,
                          2500, -300, 0) == 0);

    unsigned char records[ASS_DIAG_RECORD_SIZE * 8];
    size_t bytes = ass_diag_export(renderer, 1000, SIZE_MAX,
                                   records, sizeof(records));
    CHECK(bytes == 2 * ASS_DIAG_RECORD_SIZE);

    ASS_DiagRecord record;
    CHECK(ass_diag_parse(records, ASS_DIAG_RECORD_SIZE, &record));
    CHECK(record.sequence == 1);
    CHECK(record.event_index == 1);
    CHECK(record.event_start_ms == 3000);
    CHECK(record.event_duration_ms == 1000);
    CHECK(record.sync_offset_ms == 200);
    CHECK(record.active_event_count == 1);
    CHECK(record.track_event_count == 2);
    CHECK(record.track_name_length == strlen("show.ass"));
    CHECK(!strcmp(record.track_name, "show.ass"));
    CHECK(!strcmp(record.text_preview, "World"));
    CHECK(record.text_length == strlen("World"));
    CHECK(record.key_id == 7);
    CHECK(record.reason == ASS_DIAG_REASON_DESYNC);
    CHECK(record.track_hash != 0);

    CHECK(ass_diag_verify(records, ASS_DIAG_RECORD_SIZE, key, sizeof(key)));
    unsigned char tampered[ASS_DIAG_RECORD_SIZE];
    memcpy(tampered, records, sizeof(tampered));
    tampered[160] ^= 1;
    CHECK(!ass_diag_verify(tampered, sizeof(tampered), key, sizeof(key)));
    unsigned char wrong_key[32] = { 0 };
    CHECK(!ass_diag_verify(records, ASS_DIAG_RECORD_SIZE,
                           wrong_key, sizeof(wrong_key)));

    CHECK(ass_diag_parse(records + ASS_DIAG_RECORD_SIZE,
                         ASS_DIAG_RECORD_SIZE, &record));
    CHECK(record.sequence == 2);
    CHECK(record.event_index == 0);
    CHECK(record.sync_offset_ms == -300);
    CHECK(record.frame_time_ms == 2500);

    CHECK(ass_diag_report(renderer, track, ASS_DIAG_REASON_MISSING_EVENT,
                          4500, ASS_DIAG_OFFSET_UNKNOWN, -1) == 0);
    CHECK(ass_diag_export(renderer, 1000, SIZE_MAX,
                          records, sizeof(records)) == 0);

    bytes = ass_diag_export(renderer, 2000, SIZE_MAX,
                            records, sizeof(records));
    CHECK(bytes == ASS_DIAG_RECORD_SIZE);
    CHECK(ass_diag_parse(records, ASS_DIAG_RECORD_SIZE, &record));
    CHECK(record.event_index == 1);
    CHECK(record.sync_offset_ms == 1500);
    CHECK(record.active_event_count == 0);

    CHECK(ass_diag_report(renderer, track, ASS_DIAG_REASON_OTHER,
                          1000, 0, 2) == -1);

    ASS_DiagStats stats;
    CHECK(ass_diag_get_stats(renderer, &stats) == 0);
    CHECK(stats.exported_records == 3);
    CHECK(stats.rejected_reports == 1);
    CHECK(stats.rate_limited_exports == 1);

    config.max_bytes = ASS_DIAG_RECORD_SIZE * 4;
    config.report_budget_bytes = ASS_DIAG_RECORD_SIZE * 4;
    CHECK(ass_diag_enable(renderer, &config) == 0);
    for (int i = 0; i < 10; i++) {
        CHECK(ass_diag_report(renderer, track, ASS_DIAG_REASON_DESYNC,
                              3200 + i, i, -1) == 0);
    }
    CHECK(ass_diag_get_stats(renderer, &stats) == 0);
    CHECK(stats.stored_records == 4);
    CHECK(stats.stored_bytes == 4 * ASS_DIAG_RECORD_SIZE);
    CHECK(stats.dropped_records == 6);
    CHECK(stats.pending_records == 4);

    bytes = ass_diag_export(renderer, 3000, SIZE_MAX,
                            records, sizeof(records));
    CHECK(bytes == 4 * ASS_DIAG_RECORD_SIZE);
    CHECK(ass_diag_parse(records, ASS_DIAG_RECORD_SIZE, &record));
    CHECK(record.sequence == 7);

    ass_diag_disable(renderer);
    CHECK(ass_diag_get_stats(renderer, &stats) == -1);
    CHECK(ass_diag_report(renderer, track, ASS_DIAG_REASON_OTHER,
                          0, 0, -1) == -1);

    ass_free_track(track);
    ass_renderer_done(renderer);
    ass_library_done(library);
    return 0;
}

int main(void)
{
    if (known_hmac_vector())
        return 1;
    return diagnostic_tests();
}
