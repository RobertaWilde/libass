#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ass.h"
#include "ass_timeline.h"

static int failures;

#define CHECK(cond, message) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", message, __FILE__, __LINE__); \
            failures++; \
        } \
    } while (0)

static ASS_Track *new_test_track(int n_events)
{
    ASS_Track *track = ass_new_track(NULL);
    if (!track)
        return NULL;

    for (int i = 0; i < n_events; i++) {
        int id = ass_alloc_event(track);
        if (id < 0)
            return track;
        track->events[id].Start = 0;
        track->events[id].Duration = 0;
    }
    return track;
}

static void test_vfr_mapping_and_cross_frame(void)
{
    static const long long timestamps[] = {0, 33, 66, 100, 133, 166, 200};
    ASS_Track *track = new_test_track(3);
    CHECK(track != NULL, "track allocation");
    if (!track)
        return;

    track->events[0].Start = 90;
    track->events[0].Duration = 60;
    track->events[1].Start = 300;
    track->events[1].Duration = 50;
    track->events[2].Start = 100;
    track->events[2].Duration = 100;

    CHECK(ass_track_set_frame_timeline(track, timestamps,
             sizeof(timestamps) / sizeof(timestamps[0])) == 0,
          "set VFR timeline");
    CHECK(ass_track_map_event_frames(track) == 2, "map two in-range events");

    int count;
    const ASS_EventFrame *map = ass_track_get_event_frame_map(track, &count);
    CHECK(map != NULL && count == 3, "mapping table available");
    if (map && count == 3) {
        CHECK(map[0].Start == 90 && map[0].MappedFrame == 3 &&
              map[0].EndFrame == 5,
              "event starts at first frame and spans later frames");
        CHECK(map[0].Flags & ASS_FRAME_MAP_SPANS_FRAMES,
              "cross-frame flag");
        CHECK(map[1].MappedFrame == ASS_FRAME_INVALID &&
              (map[1].Flags & ASS_FRAME_MAP_OUT_OF_RANGE),
              "out-of-range event detected");
        CHECK(map[2].MappedFrame == 3 && map[2].EndFrame == 6,
              "event end maps to first frame at or after end");
    }

    CHECK(ass_track_map_timestamp_to_frame(track, 99) == 2,
          "timestamp maps to preceding frame");
    CHECK(ass_track_map_timestamp_to_frame(track, 100) == 3,
          "exact timestamp maps to its frame");
    CHECK(ass_track_map_timestamp_to_frame(track, 250) == ASS_FRAME_INVALID,
          "timestamp after timeline is out of range");

    ass_free_track(track);
}

static void test_timestamp_regression(void)
{
    static const long long timestamps[] = {0, 40, 20, 80};
    ASS_Track *track = new_test_track(1);
    CHECK(track != NULL, "track allocation");
    if (!track)
        return;
    track->events[0].Start = 30;
    track->events[0].Duration = 10;

    CHECK(ass_track_set_frame_timeline(track, timestamps, 4) == 0,
          "accept regressing timeline");
    CHECK(ass_track_map_event_frames(track) == 1,
          "map with normalized regressing timeline");

    ASS_FrameMappingStats stats;
    CHECK(ass_track_get_frame_mapping_stats(track, &stats) == 0,
          "get mapping stats");
    CHECK(stats.NonMonotonicTimestamps == 1,
          "timestamp regression is counted");
    CHECK(ass_track_map_timestamp_to_frame(track, 20) == 0,
          "regressing timestamp maps safely");

    ass_free_track(track);
}

static void test_zero_frame_rate_and_cfr(void)
{
    ASS_Track *track = new_test_track(1);
    CHECK(track != NULL, "track allocation");
    if (!track)
        return;
    track->events[0].Start = 1000;
    track->events[0].Duration = 1000;

    CHECK(ass_track_set_frame_rate(track, 0.0) == -1,
          "zero frame rate rejected");
    CHECK(ass_track_map_event_frames(track) == -1,
          "mapping unavailable without a timeline");

    CHECK(ass_track_set_frame_rate(track, 25.0) == 0,
          "positive frame rate accepted");
    CHECK(ass_track_map_event_frames(track) == 1, "CFR event mapped");
    CHECK(ass_track_map_timestamp_to_frame(track, 999) == 24,
          "CFR timestamp before frame maps backward");
    CHECK(ass_track_map_timestamp_to_frame(track, 1000) == 25,
          "CFR exact frame timestamp");

    int count;
    const ASS_EventFrame *map = ass_track_get_event_frame_map(track, &count);
    CHECK(map != NULL && count == 1 && map[0].MappedFrame == 25,
          "CFR event starts at frame 25");

    ass_free_track(track);
}

static void test_actual_frame_and_deviation(void)
{
#ifdef _WIN32
    puts("actual-frame test skipped on Windows (internal symbol not exported)");
    return;
#else
    static const long long timestamps[] = {0, 33, 66, 100, 133, 166, 200};
    ASS_Track *track = new_test_track(1);
    CHECK(track != NULL, "track allocation");
    if (!track)
        return;
    track->events[0].Start = 90;
    track->events[0].Duration = 60;

    CHECK(ass_track_set_frame_timeline(track, timestamps, 7) == 0,
          "set VFR timeline");
    long long actual_frame;
    CHECK(ass_timeline_begin_frame(track, 133, &actual_frame) && actual_frame == 4,
          "frame state for skipped start");
    ass_timeline_mark_event(track, 0, actual_frame);

    ASS_FrameMappingStats stats;
    CHECK(ass_track_get_frame_mapping_stats(track, &stats) == 0,
          "get deviation stats");
    CHECK(stats.RenderedEvents == 1 && stats.DeviatedEvents == 1,
          "actual frame deviation detected");
    CHECK(stats.MaxDeviationFrames == 1 && stats.MaxDeviationMs == 33,
          "deviation magnitude recorded");

    int count;
    const ASS_EventFrame *map = ass_track_get_event_frame_map(track, &count);
    CHECK(map && count == 1 && map[0].MappedFrame == 3 &&
          map[0].RenderedFrame == 4 && map[0].FrameDeviation == 1,
          "mapping table records actual rendered frame");

    CHECK(ass_timeline_begin_frame(track, 33, &actual_frame),
          "backward timestamp accepted");
    CHECK(ass_track_get_frame_mapping_stats(track, &stats) == 0 &&
          stats.BackwardSeeks == 1 && stats.DeviatedEvents == 0,
          "backward timestamp resets deviation state");
    CHECK((ass_track_get_event_frame_map(track, &count))[0].RenderedFrame ==
          ASS_FRAME_INVALID,
          "rendered frame reset on backward seek");

    ass_free_track(track);
#endif
}

static void test_mapping_performance(void)
{
    enum { EVENT_COUNT = 10000, FRAME_COUNT = 10000 };
    long long *timestamps = malloc(FRAME_COUNT * sizeof(*timestamps));
    ASS_Track *track = new_test_track(EVENT_COUNT);
    CHECK(timestamps != NULL && track != NULL, "performance test allocation");
    if (!timestamps || !track) {
        free(timestamps);
        ass_free_track(track);
        return;
    }

    for (int i = 0; i < FRAME_COUNT; i++)
        timestamps[i] = (long long) i * 33;
    for (int i = 0; i < EVENT_COUNT; i++) {
        track->events[i].Start = (long long) i * 30;
        track->events[i].Duration = 1000;
    }

    CHECK(ass_track_set_frame_timeline(track, timestamps, FRAME_COUNT) == 0,
          "set performance timeline");

    clock_t start = clock();
    int mapped = ass_track_map_event_frames(track);
    clock_t end = clock();
    double elapsed_ms = (double) (end - start) * 1000.0 / CLOCKS_PER_SEC;

    CHECK(mapped == EVENT_COUNT, "all performance events mapped");
    CHECK(elapsed_ms <= 20.0, "10k event mapping within 20 ms");
    printf("10k event mapping: %.3f ms\n", elapsed_ms);

    free(timestamps);
    ass_free_track(track);
}

int main(void)
{
    test_vfr_mapping_and_cross_frame();
    test_timestamp_regression();
    test_zero_frame_rate_and_cfr();
    test_actual_frame_and_deviation();
    test_mapping_performance();

    if (failures) {
        fprintf(stderr, "%d frame mapping test(s) failed\n", failures);
        return 1;
    }
    puts("frame mapping tests passed");
    return 0;
}
