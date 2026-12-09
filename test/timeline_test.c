#include "ass.h"

#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <io.h>
#define access _access
#ifndef R_OK
#define R_OK 4
#endif
#else
#include <pthread.h>
#include <unistd.h>
#endif

#define CHECK(condition, message) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAILED: %s (%s:%d)\n", message, __FILE__, __LINE__); \
        exit(1); \
    } \
} while (0)

static void init_event(ASS_Event *event, long long start, long long duration,
                       int layer, int read_order)
{
    memset(event, 0, sizeof(*event));
    event->Start = start;
    event->Duration = duration;
    event->Layer = layer;
    event->ReadOrder = read_order;
}

static bool contains_event(const ASS_TimelineEntry *entries, size_t count,
                           int event_id)
{
    for (size_t index = 0; index < count; index++) {
        if (entries[index].event_id == event_id)
            return true;
    }
    return false;
}

static void test_frame_rates_and_speed(void)
{
    static const int frame_rates[] = { 24, 30, 60 };
    static const double speeds[] = { 0.5, 1.0, 2.0 };

    ASS_Event events[2];
    init_event(&events[0], 0, 2000, 0, 0);
    init_event(&events[1], 1000, 2000, 0, 1);

    for (size_t rate_index = 0;
         rate_index < sizeof(frame_rates) / sizeof(frame_rates[0]);
         rate_index++) {
        for (size_t speed_index = 0;
             speed_index < sizeof(speeds) / sizeof(speeds[0]);
             speed_index++) {
            ASS_Timeline *timeline = ass_timeline_new(NULL, 8);
            CHECK(timeline, "timeline allocation");
            CHECK(ass_timeline_set_events(timeline, events, 2) == 0,
                  "timeline event setup");

            const long long cut_time = 1000;
            ass_timeline_notify_cut(timeline, cut_time);

            double frame_duration =
                1000.0 / frame_rates[rate_index] * speeds[speed_index];
            double frame_time = 0.0;
            while (frame_time < cut_time)
                frame_time += frame_duration;
            long long now = (long long) ceil(frame_time);

            ASS_TimelineEntry entries[8];
            ASS_TimelineDecision decision;
            size_t active = ass_timeline_query(timeline, now,
                                               entries, 8, &decision);
            CHECK(active > 0, "new subtitle must remain visible after cut");
            CHECK(contains_event(entries, active, 1),
                  "new subtitle missing after cut");
            CHECK(!contains_event(entries, active, 0),
                  "old subtitle survived a cut");
            CHECK(decision.status & ASS_TIMELINE_STATUS_CUT_ACTIVE,
                  "cut status not observable");

            ass_timeline_free(timeline);
        }
    }
}

static void test_malformed_event_data(void)
{
    ASS_Event events[6];
    init_event(&events[0], 500, 1000, 1, 0);
    init_event(&events[1], 0, 1200, 0, 1);
    init_event(&events[2], 100, 4000, 0, 2);
    init_event(&events[3], 1000, 100, 0, 3);
    init_event(&events[4], 700, 0, 0, 4);
    init_event(&events[5], LLONG_MAX, LLONG_MAX, 0, 5);

    ASS_Timeline *timeline = ass_timeline_new(NULL, 32);
    CHECK(timeline, "timeline allocation");
    CHECK(ass_timeline_set_events(timeline, events, 6) == 0,
          "malformed events must be accepted safely");
    CHECK(ass_timeline_set_media_duration(timeline, 1200) == 0,
          "media duration setup");

    ASS_TimelineEntry entries[32];
    ASS_TimelineDecision decision;

    size_t active = ass_timeline_query(timeline, 700, entries, 32,
                                       &decision);
    CHECK(active == 3, "unexpected active count for malformed overlap");
    CHECK(decision.status & ASS_TIMELINE_STATUS_UNSORTED_EVENTS,
          "reverse timestamp order not reported");
    CHECK(decision.status & ASS_TIMELINE_STATUS_OVERLAPPING_EVENTS,
          "overlap not reported");
    CHECK(decision.status & ASS_TIMELINE_STATUS_INVALID_EVENTS,
          "invalid event not reported");
    CHECK(decision.status & ASS_TIMELINE_STATUS_EVENTS_AFTER_MEDIA,
          "event past media duration not reported");

    active = ass_timeline_query(timeline, 1200, entries, 32, &decision);
    CHECK(active == 0, "events must stop at media duration");
    CHECK(decision.status & ASS_TIMELINE_STATUS_AFTER_MEDIA,
          "end-of-media status not reported");

    active = ass_timeline_query(timeline, LLONG_MIN, entries, 32, &decision);
    CHECK(active == 0, "extreme minimum timestamp must be safe");
    active = ass_timeline_query(timeline, LLONG_MAX, entries, 32, &decision);
    CHECK(active == 0, "extreme maximum timestamp must be safe");

    CHECK(ass_timeline_set_track(timeline, NULL) == -1,
          "NULL track must be rejected");
    CHECK(ass_timeline_set_events(timeline, NULL, 1) == -1,
          "NULL event array must be rejected");
    CHECK(ass_timeline_set_events(timeline, NULL, 0) == 0,
          "empty event snapshot must clear safely");

    ass_timeline_free(timeline);
}

static void test_active_entry_limit(void)
{
    const size_t event_count = 1024;
    ASS_Event *events = calloc(event_count, sizeof(*events));
    CHECK(events, "dense event allocation");
    for (size_t index = 0; index < event_count; index++)
        init_event(&events[index], 0, 5000, (int) index, (int) index);

    ASS_Timeline *timeline = ass_timeline_new(NULL, 8);
    CHECK(timeline, "timeline allocation");
    CHECK(ass_timeline_set_events(timeline, events, event_count) == 0,
          "dense event setup");

    ASS_TimelineEntry entries[16];
    ASS_TimelineDecision decision;
    for (int iteration = 0; iteration < 100; iteration++) {
        size_t active = ass_timeline_query(timeline, 10, entries, 16,
                                           &decision);
        CHECK(active <= 8, "configured active cap exceeded");
        CHECK(decision.status & ASS_TIMELINE_STATUS_TRUNCATED,
              "dense overflow not reported");
        CHECK(decision.active_count <= 9,
              "query work is not bounded by the active cap");
    }

    ass_timeline_free(timeline);

    timeline = ass_timeline_new(NULL, 0);
    CHECK(timeline, "default timeline allocation");
    CHECK(ass_timeline_set_events(timeline, events, event_count) == 0,
          "default cap setup");
    size_t active = ass_timeline_query(timeline, 10, entries, 3, &decision);
    CHECK(active <= 3, "caller capacity exceeded");
    CHECK(decision.status & ASS_TIMELINE_STATUS_TRUNCATED,
          "caller capacity overflow not reported");

    ass_timeline_free(timeline);
    free(events);
}

static uint32_t random_state = 0x74605u;

static uint32_t next_random(void)
{
    random_state = random_state * 1664525u + 1013904223u;
    return random_state;
}

static long long safe_event_end(const ASS_Event *event)
{
    if (event->Start >= 0 &&
        event->Duration > LLONG_MAX - event->Start)
        return LLONG_MAX;
    return event->Start + event->Duration;
}

static void test_randomized_selection(void)
{
    enum { EVENT_COUNT = 48, RANDOM_CASES = 4000 };
    ASS_Event events[EVENT_COUNT];
    ASS_TimelineEntry entries[ASS_TIMELINE_ABSOLUTE_MAX_ACTIVE];
    ASS_TimelineDecision decision;

    ASS_Timeline *timeline = ass_timeline_new(
        NULL, ASS_TIMELINE_ABSOLUTE_MAX_ACTIVE);
    CHECK(timeline, "randomized timeline allocation");

    for (int test_case = 0; test_case < RANDOM_CASES; test_case++) {
        for (int event_index = 0; event_index < EVENT_COUNT; event_index++) {
            long long start = (long long) (next_random() % 12000) - 200;
            long long duration = (long long) (next_random() % 1800) - 50;
            init_event(&events[event_index], start, duration,
                       (int) (next_random() % 4),
                       event_index);
        }
        CHECK(ass_timeline_set_events(timeline, events, EVENT_COUNT) == 0,
              "randomized event setup");

        long long media_duration =
            next_random() % 3 ? (long long) (next_random() % 13000) : -1;
        CHECK(ass_timeline_set_media_duration(timeline, media_duration) == 0,
              "randomized media duration setup");

        ass_timeline_reset_cut(timeline);
        bool has_cut = next_random() % 2;
        long long cut_time = (long long) (next_random() % 12000) - 200;
        if (has_cut)
            ass_timeline_notify_cut(timeline, cut_time);

        long long now = (long long) (next_random() % 15000) - 500;
        size_t active = ass_timeline_query(
            timeline, now, entries, ASS_TIMELINE_ABSOLUTE_MAX_ACTIVE,
            &decision);

        size_t expected_count = 0;
        for (int event_index = 0; event_index < EVENT_COUNT; event_index++) {
            const ASS_Event *event = events + event_index;
            if (event->Duration <= 0 || event->Start > now)
                continue;
            if (now >= safe_event_end(event))
                continue;
            if (has_cut && now >= cut_time && event->Start < cut_time)
                continue;
            if (media_duration >= 0 && now >= media_duration)
                continue;
            expected_count++;
        }

        CHECK(active == expected_count,
              "randomized query count differs from brute force");
        CHECK(!(decision.status & ASS_TIMELINE_STATUS_TRUNCATED),
              "randomized query unexpectedly truncated");
    }

    ass_timeline_free(timeline);
}

typedef struct {
    ASS_Timeline *timeline;
    const ASS_Event *events;
    int thread_index;
    int failed;
} ConcurrencyContext;

enum {
    CONCURRENT_THREADS = 4,
    CUTS_PER_THREAD = 250,
};

#ifndef _WIN32
static void *run_concurrent_cuts(void *opaque)
{
    ConcurrencyContext *context = opaque;
    ASS_TimelineEntry entries[8];
    ASS_TimelineDecision decision;

    for (int step = 0; step < CUTS_PER_THREAD; step++) {
        int cut_index = context->thread_index * CUTS_PER_THREAD + step;
        long long cut_time = 1000 + cut_index * 10;
        ass_timeline_notify_cut(context->timeline, cut_time);

        size_t active = ass_timeline_query(context->timeline, cut_time,
                                           entries, 8, &decision);
        if (decision.status & ASS_TIMELINE_STATUS_CUT_ACTIVE) {
            for (size_t index = 0; index < active; index++) {
                if (entries[index].Start < decision.cut_time) {
                    context->failed = 1;
                    return NULL;
                }
            }
        }
    }
    return NULL;
}
#endif

static void test_concurrent_cuts(void)
{
#ifdef _WIN32
    fprintf(stderr, "Skipping concurrency test on Windows\n");
#else
    const int total_events = CONCURRENT_THREADS * CUTS_PER_THREAD + 1;
    ASS_Event *events = calloc(total_events, sizeof(*events));
    CHECK(events, "concurrency event allocation");

    init_event(&events[total_events - 1], 0, LLONG_MAX, 0, 0);
    for (int index = 0; index < CONCURRENT_THREADS * CUTS_PER_THREAD;
         index++) {
        init_event(&events[index], 1000 + index * 10, 20, 0, index + 1);
    }

    ASS_Timeline *timeline = ass_timeline_new(NULL, 8);
    CHECK(timeline, "timeline allocation");
    CHECK(ass_timeline_set_events(timeline, events, total_events) == 0,
          "concurrency event setup");

    pthread_t threads[CONCURRENT_THREADS];
    ConcurrencyContext contexts[CONCURRENT_THREADS];
    for (int thread = 0; thread < CONCURRENT_THREADS; thread++) {
        contexts[thread].timeline = timeline;
        contexts[thread].events = events;
        contexts[thread].thread_index = thread;
        contexts[thread].failed = 0;
        CHECK(pthread_create(&threads[thread], NULL, run_concurrent_cuts,
                             &contexts[thread]) == 0,
              "thread creation");
    }
    for (int thread = 0; thread < CONCURRENT_THREADS; thread++) {
        CHECK(pthread_join(threads[thread], NULL) == 0, "thread join");
        CHECK(!contexts[thread].failed, "cut allowed a stale prefix event");
    }

    const long long final_cut =
        1000 + (CONCURRENT_THREADS * CUTS_PER_THREAD - 1) * 10;
    ASS_TimelineEntry entries[8];
    ASS_TimelineDecision decision;
    size_t active = ass_timeline_query(timeline, final_cut, entries, 8,
                                       &decision);
    CHECK(active == 1, "final cut lost or retained stale subtitles");
    CHECK(entries[0].event_id == total_events - 2,
          "final cut selected the wrong subtitle");
    CHECK(decision.cut_generation >=
          CONCURRENT_THREADS * CUTS_PER_THREAD,
          "cut notifications were lost");

    ass_timeline_free(timeline);
    free(events);
#endif
}

static uint64_t monotonic_ns(void)
{
    struct timespec timestamp;
    clock_gettime(CLOCK_MONOTONIC, &timestamp);
    return (uint64_t) timestamp.tv_sec * 1000000000ULL +
           (uint64_t) timestamp.tv_nsec;
}

volatile size_t benchmark_sink;

static uint64_t run_legacy_scan(const ASS_Event *events, size_t event_count,
                                int queries)
{
    uint64_t start = monotonic_ns();
    for (int query = 0; query < queries; query++) {
        long long now = (long long) (((query * 7919ULL) % event_count) * 10);
        size_t found = 0;
        for (size_t index = 0; index < event_count; index++) {
            if (events[index].Start <= now &&
                now < events[index].Start + events[index].Duration)
                found++;
        }
        benchmark_sink += found;
    }
    return monotonic_ns() - start;
}

static uint64_t run_timeline_query(ASS_Timeline *timeline, size_t event_count,
                                   int queries)
{
    ASS_TimelineEntry entries[16];
    ASS_TimelineDecision decision;
    uint64_t start = monotonic_ns();
    for (int query = 0; query < queries; query++) {
        long long now = (long long) (((query * 7919ULL) % event_count) * 10);
        size_t found = ass_timeline_query(timeline, now, entries, 16,
                                          &decision);
        benchmark_sink += found;
    }
    return monotonic_ns() - start;
}

static void test_query_cost(void)
{
    const size_t event_count = 30000;
    const int queries = 5000;
    ASS_Event *events = calloc(event_count, sizeof(*events));
    CHECK(events, "benchmark event allocation");
    for (size_t index = 0; index < event_count; index++)
        init_event(&events[index], (long long) index * 10, 10, 0, (int) index);

    ASS_Timeline *timeline = ass_timeline_new(NULL, 64);
    CHECK(timeline, "timeline allocation");
    CHECK(ass_timeline_set_events(timeline, events, event_count) == 0,
          "benchmark event setup");

    uint64_t legacy_best = UINT64_MAX;
    uint64_t timeline_best = UINT64_MAX;
    for (int round = 0; round < 3; round++) {
        uint64_t legacy = run_legacy_scan(events, event_count, queries);
        uint64_t arbiter = run_timeline_query(timeline, event_count, queries);
        if (legacy < legacy_best)
            legacy_best = legacy;
        if (arbiter < timeline_best)
            timeline_best = arbiter;
    }

    CHECK(timeline_best * 100 <= legacy_best * 105,
          "timeline decision cost exceeded 1.05x legacy scan");

    ass_timeline_free(timeline);
    free(events);
}

static ASS_Track *make_render_track(ASS_Library *library)
{
    ASS_Track *track = ass_new_track(library);
    CHECK(track, "track allocation");
    track->track_type = TRACK_TYPE_ASS;
    track->PlayResX = 384;
    track->PlayResY = 288;

    int event_id = ass_alloc_event(track);
    CHECK(event_id == 0, "event allocation");
    ASS_Event *event = track->events + event_id;
    event->Start = 0;
    event->Duration = 5000;
    event->Layer = 0;
    event->Style = 0;
    event->ReadOrder = 0;
    event->Text = strdup("OLD SUBTITLE");
    CHECK(event->Text, "event text allocation");
    return track;
}

static void test_renderer_cut_integration(void)
{
    const char *font_path =
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf";
    if (access(font_path, R_OK) != 0) {
        fprintf(stderr, "Skipping renderer integration: no test font\n");
        return;
    }

    ASS_Library *library = ass_library_init();
    CHECK(library, "library initialization");
    ASS_Track *track = make_render_track(library);

    ASS_Renderer *renderer = ass_renderer_init(library);
    CHECK(renderer, "renderer initialization");
    ass_set_frame_size(renderer, 320, 240);
    ass_set_fonts(renderer, font_path, "DejaVu Sans",
                  ASS_FONTPROVIDER_NONE, NULL, 0);

    int changed = 0;
    ASS_Image *images = ass_render_frame(renderer, track, 900, &changed);
    CHECK(images, "subtitle did not render before the cut");

    ASS_Timeline *timeline = ass_timeline_new(NULL, 8);
    CHECK(timeline, "renderer timeline allocation");
    CHECK(ass_timeline_set_track(timeline, track) == 0,
          "renderer timeline track setup");

    ass_renderer_notify_cut(renderer, 1000);
    images = ass_render_frame(renderer, track, 1000, &changed);
    CHECK(!images, "old subtitle survived the renderer cut");

    CHECK(ass_renderer_set_timeline(renderer, timeline) == 0,
          "renderer timeline attachment");
    images = ass_render_frame(renderer, track, 1000, &changed);
    CHECK(!images, "timeline did not inherit the renderer cut");

    int event_id = ass_alloc_event(track);
    CHECK(event_id == 1, "new event allocation");
    ASS_Event *event = track->events + event_id;
    event->Start = 1000;
    event->Duration = 5000;
    event->Style = 0;
    event->ReadOrder = 1;
    event->Text = strdup("NEW SUBTITLE");
    CHECK(event->Text, "new event text allocation");

    images = ass_render_frame(renderer, track, 1000, &changed);
    CHECK(images, "new subtitle did not render after automatic refresh");

    CHECK(ass_renderer_set_timeline(renderer, NULL) == 0,
          "renderer timeline detach");
    ass_renderer_reset_cut(renderer);
    ass_timeline_free(timeline);
    ass_renderer_done(renderer);
    ass_free_track(track);
    ass_library_done(library);
}

static void test_corrupt_subtitle_input(void)
{
    char damaged[] =
        "[Script Info]\n"
        "ScriptType: v4.00+\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, "
        "ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, "
        "Alignment, MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Arial,20,&H00FFFFFF,&H000000FF,&H00000000,"
        "&H00000000,0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,1\n"
        "[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, "
        "MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:05.00,0:00:01.00,Default,,0,0,0,,BROKEN\n"
        "Dialogue: 0,0:00:09.0";

    ASS_Library *library = ass_library_init();
    CHECK(library, "library initialization");
    ASS_Timeline *timeline = ass_timeline_new(library, 8);
    CHECK(timeline, "timeline allocation");

    ASS_Track *track = ass_read_memory(library, damaged, strlen(damaged), NULL);
    if (track) {
        CHECK(ass_timeline_set_track(timeline, track) == 0,
              "corrupt track snapshot");
    } else {
        CHECK(ass_timeline_set_events(timeline, NULL, 0) == 0,
              "empty corrupt fallback");
    }

    ASS_TimelineEntry entries[8];
    ASS_TimelineDecision decision;
    size_t active = ass_timeline_query(timeline, 3000, entries, 8,
                                       &decision);
    CHECK(active == 0, "corrupt input produced bogus active subtitles");

    ass_timeline_free(timeline);
    if (track)
        ass_free_track(track);
    ass_library_done(library);
}

int main(void)
{
    test_frame_rates_and_speed();
    test_malformed_event_data();
    test_active_entry_limit();
    test_randomized_selection();
    test_concurrent_cuts();
    test_query_cost();
    test_renderer_cut_integration();
    test_corrupt_subtitle_input();
    puts("timeline tests passed");
    return 0;
}
