#include "config.h"
#include "ass_compat.h"

#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "ass.h"
#include "ass_utils.h"
#include "ass_timeline.h"

struct ass_frame_timeline {
    long long *timestamps;
    int n_frames;
    double frame_rate;
    int non_monotonic;
    int backward_seeks;
    long long last_render_timestamp;
    bool has_last_render_timestamp;
};

static void frame_timeline_free(struct ass_frame_timeline *timeline)
{
    if (!timeline)
        return;
    free(timeline->timestamps);
    free(timeline);
}

static long long event_end(const ASS_Event *event)
{
    if (event->Duration <= 0)
        return event->Start;
    if (event->Start > LLONG_MAX - event->Duration)
        return LLONG_MAX;
    return event->Start + event->Duration;
}

static long long abs_long_long(long long value)
{
    if (value == LLONG_MIN)
        return LLONG_MAX;
    return value < 0 ? -value : value;
}

static long long vfr_first_at_or_after(const struct ass_frame_timeline *timeline,
                                       long long timestamp)
{
    int lo = 0;
    int hi = timeline->n_frames;

    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (timeline->timestamps[mid] < timestamp)
            lo = mid + 1;
        else
            hi = mid;
    }

    return lo < timeline->n_frames ? lo : ASS_FRAME_INVALID;
}

static long long vfr_last_at_or_before(const struct ass_frame_timeline *timeline,
                                       long long timestamp)
{
    int lo = 0;
    int hi = timeline->n_frames;

    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (timeline->timestamps[mid] <= timestamp)
            lo = mid + 1;
        else
            hi = mid;
    }

    return lo > 0 ? lo - 1 : ASS_FRAME_INVALID;
}

static long long vfr_frame_for_render(const struct ass_frame_timeline *timeline,
                                      long long timestamp)
{
    long long last = vfr_last_at_or_before(timeline, timestamp);
    if (last == ASS_FRAME_INVALID)
        return ASS_FRAME_INVALID;

    long long value = timeline->timestamps[last];
    int lo = 0;
    int hi = timeline->n_frames;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (timeline->timestamps[mid] < value)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static long long cfr_first_at_or_after(const struct ass_frame_timeline *timeline,
                                       long long timestamp)
{
    double value = (double) timestamp * timeline->frame_rate / 1000.0;
    if (value > (double) LLONG_MAX)
        return ASS_FRAME_INVALID;
    if (value < 0)
        value = 0;

    long long frame = (long long) ceil(value - 1e-9);
    return frame >= 0 ? frame : ASS_FRAME_INVALID;
}

static long long timeline_frame_at_or_after(
    const struct ass_frame_timeline *timeline, long long timestamp)
{
    if (!timeline)
        return ASS_FRAME_INVALID;
    if (timeline->timestamps)
        return vfr_first_at_or_after(timeline, timestamp);
    if (timeline->frame_rate > 0)
        return cfr_first_at_or_after(timeline, timestamp);
    return ASS_FRAME_INVALID;
}

static long long timeline_frame_clamped(
    const struct ass_frame_timeline *timeline, long long timestamp)
{
    if (!timeline)
        return ASS_FRAME_INVALID;

    if (timeline->timestamps) {
        if (!timeline->n_frames)
            return ASS_FRAME_INVALID;
        long long frame = vfr_frame_for_render(timeline, timestamp);
        if (frame == ASS_FRAME_INVALID)
            return 0;
        return frame;
    }

    if (timeline->frame_rate > 0) {
        double value = (double) timestamp * timeline->frame_rate / 1000.0;
        if (value < 0)
            value = 0;
        if (value > (double) LLONG_MAX)
            return LLONG_MAX;
        return (long long) floor(value + 1e-9);
    }

    return ASS_FRAME_INVALID;
}

static long long frame_timestamp(const struct ass_frame_timeline *timeline,
                                 long long frame)
{
    if (!timeline || frame < 0 || frame == ASS_FRAME_INVALID)
        return ASS_FRAME_INVALID;

    if (timeline->timestamps) {
        if (frame >= timeline->n_frames)
            return ASS_FRAME_INVALID;
        return timeline->timestamps[frame];
    }

    if (timeline->frame_rate > 0) {
        double value = (double) frame * 1000.0 / timeline->frame_rate;
        if (value > (double) LLONG_MAX)
            return LLONG_MAX;
        return (long long) llround(value);
    }

    return ASS_FRAME_INVALID;
}

static void reset_runtime_state(ASS_Track *track)
{
    track->frame_map_stats.RenderedEvents = 0;
    track->frame_map_stats.DeviatedEvents = 0;
    track->frame_map_stats.MaxDeviationFrames = 0;
    track->frame_map_stats.TotalDeviationFrames = 0;
    track->frame_map_stats.MaxDeviationMs = 0;
    track->frame_map_stats.TotalDeviationMs = 0;

    for (int i = 0; i < track->n_frame_map; i++) {
        ASS_EventFrame *entry = track->frame_map + i;
        entry->RenderedFrame = ASS_FRAME_INVALID;
        entry->LastRenderedFrame = ASS_FRAME_INVALID;
        entry->FrameDeviation = 0;
        entry->TimeDeviation = 0;
        entry->Flags &= ~(ASS_FRAME_MAP_RENDERED | ASS_FRAME_MAP_DEVIATION);
    }
}

static int build_event_frame_map(ASS_Track *track)
{
    struct ass_frame_timeline *timeline = track->frame_timeline;
    if (!timeline)
        return -1;

    const int n_events = track->n_events;
    if (n_events > 0 && !ASS_REALLOC_ARRAY(track->frame_map, n_events)) {
        track->frame_map_dirty = 1;
        return -1;
    }

    track->n_frame_map = n_events;
    memset(&track->frame_map_stats, 0, sizeof(track->frame_map_stats));
    track->frame_map_stats.TimelineFrames = timeline->n_frames;
    track->frame_map_stats.Events = n_events;
    track->frame_map_stats.NonMonotonicTimestamps = timeline->non_monotonic;
    track->frame_map_stats.BackwardSeeks = timeline->backward_seeks;

    int mapped = 0;
    for (int i = 0; i < n_events; i++) {
        ASS_Event *event = track->events + i;
        ASS_EventFrame *entry = track->frame_map + i;

        memset(entry, 0, sizeof(*entry));
        entry->Event = event;
        entry->EventIndex = i;
        entry->Start = event->Start;
        entry->MappedFrame = ASS_FRAME_INVALID;
        entry->RenderedFrame = ASS_FRAME_INVALID;
        entry->EndFrame = ASS_FRAME_INVALID;
        entry->LastRenderedFrame = ASS_FRAME_INVALID;

        long long start_frame =
            timeline_frame_at_or_after(timeline, event->Start);
        if (start_frame == ASS_FRAME_INVALID) {
            entry->Flags = ASS_FRAME_MAP_OUT_OF_RANGE;
            track->frame_map_stats.OutOfRangeEvents++;
            continue;
        }

        long long end_frame =
            timeline_frame_at_or_after(timeline, event_end(event));
        if (end_frame == ASS_FRAME_INVALID)
            end_frame = timeline->timestamps ? timeline->n_frames : LLONG_MAX;
        if (end_frame < start_frame)
            end_frame = start_frame;

        entry->MappedFrame = start_frame;
        entry->EndFrame = end_frame;
        entry->Flags = ASS_FRAME_MAP_VALID;
        if (end_frame - start_frame > 1)
            entry->Flags |= ASS_FRAME_MAP_SPANS_FRAMES;

        mapped++;
        track->frame_map_stats.MappedEvents++;
    }

    track->frame_map_dirty = 0;
    return mapped;
}

int ass_timeline_prepare(ASS_Track *track, bool force)
{
    if (!track || !track->frame_timeline)
        return -1;
    if (force || track->frame_map_dirty ||
        track->n_frame_map != track->n_events)
        return build_event_frame_map(track);
    return track->frame_map_stats.MappedEvents;
}

bool ass_timeline_begin_frame(ASS_Track *track, long long now,
                              long long *actual_frame)
{
    if (!track || !track->frame_timeline)
        return false;
    if (ass_timeline_prepare(track, false) < 0)
        return false;

    struct ass_frame_timeline *timeline = track->frame_timeline;
    if (timeline->has_last_render_timestamp &&
        now < timeline->last_render_timestamp) {
        timeline->backward_seeks++;
        reset_runtime_state(track);
        track->frame_map_stats.BackwardSeeks = timeline->backward_seeks;
    }
    timeline->last_render_timestamp = now;
    timeline->has_last_render_timestamp = true;

    if (actual_frame)
        *actual_frame = timeline_frame_clamped(timeline, now);
    return true;
}

void ass_timeline_mark_event(ASS_Track *track, int event_index,
                             long long actual_frame)
{
    if (!track || event_index < 0 || event_index >= track->n_frame_map ||
        actual_frame == ASS_FRAME_INVALID)
        return;

    ASS_EventFrame *entry = track->frame_map + event_index;
    if (!(entry->Flags & ASS_FRAME_MAP_VALID) ||
        entry->MappedFrame == ASS_FRAME_INVALID)
        return;

    if (!(entry->Flags & ASS_FRAME_MAP_RENDERED)) {
        entry->RenderedFrame = actual_frame;
        entry->FrameDeviation = actual_frame - entry->MappedFrame;

        long long mapped_timestamp =
            frame_timestamp(track->frame_timeline, entry->MappedFrame);
        long long actual_timestamp =
            frame_timestamp(track->frame_timeline, actual_frame);
        if (mapped_timestamp != ASS_FRAME_INVALID &&
            actual_timestamp != ASS_FRAME_INVALID)
            entry->TimeDeviation = actual_timestamp - mapped_timestamp;

        entry->Flags |= ASS_FRAME_MAP_RENDERED;
        track->frame_map_stats.RenderedEvents++;

        if (entry->FrameDeviation != 0) {
            long long abs_frames = abs_long_long(entry->FrameDeviation);
            long long abs_ms = abs_long_long(entry->TimeDeviation);

            entry->Flags |= ASS_FRAME_MAP_DEVIATION;
            track->frame_map_stats.DeviatedEvents++;
            track->frame_map_stats.TotalDeviationFrames += abs_frames;
            track->frame_map_stats.TotalDeviationMs += abs_ms;
            if (abs_frames > track->frame_map_stats.MaxDeviationFrames)
                track->frame_map_stats.MaxDeviationFrames = abs_frames;
            if (abs_ms > track->frame_map_stats.MaxDeviationMs)
                track->frame_map_stats.MaxDeviationMs = abs_ms;
        }
    }

    entry->LastRenderedFrame = actual_frame;
}

void ass_timeline_invalidate(ASS_Track *track)
{
    if (track && track->frame_timeline)
        track->frame_map_dirty = 1;
}

void ass_timeline_free(ASS_Track *track)
{
    if (!track)
        return;
    frame_timeline_free(track->frame_timeline);
    track->frame_timeline = NULL;
    free(track->frame_map);
    track->frame_map = NULL;
    track->n_frame_map = 0;
    track->frame_map_dirty = 0;
    memset(&track->frame_map_stats, 0, sizeof(track->frame_map_stats));
}

int ass_track_set_frame_timeline(ASS_Track *track,
                                 const long long *timestamps, int count)
{
    if (!track || !timestamps || count <= 0)
        return -1;
    if ((size_t) count > SIZE_MAX / sizeof(*timestamps))
        return -1;

    struct ass_frame_timeline *timeline =
        calloc(1, sizeof(struct ass_frame_timeline));
    if (!timeline)
        return -1;
    timeline->timestamps = malloc((size_t) count * sizeof(*timestamps));
    if (!timeline->timestamps) {
        free(timeline);
        return -1;
    }

    timeline->n_frames = count;
    timeline->timestamps[0] = timestamps[0];
    for (int i = 1; i < count; i++) {
        long long previous = timeline->timestamps[i - 1];
        if (timestamps[i] < previous) {
            timeline->non_monotonic++;
            timeline->timestamps[i] = previous;
        } else {
            timeline->timestamps[i] = timestamps[i];
        }
    }

    frame_timeline_free(track->frame_timeline);
    track->frame_timeline = timeline;
    track->frame_map_dirty = 1;
    return 0;
}

int ass_track_set_frame_rate(ASS_Track *track, double frame_rate)
{
    if (!track || ass_isnan(frame_rate) || !(frame_rate > 0) ||
        frame_rate > DBL_MAX)
        return -1;

    struct ass_frame_timeline *timeline =
        calloc(1, sizeof(struct ass_frame_timeline));
    if (!timeline)
        return -1;
    timeline->frame_rate = frame_rate;

    frame_timeline_free(track->frame_timeline);
    track->frame_timeline = timeline;
    track->frame_map_dirty = 1;
    return 0;
}

void ass_track_clear_frame_timeline(ASS_Track *track)
{
    ass_timeline_free(track);
}

int ass_track_map_event_frames(ASS_Track *track)
{
    return ass_timeline_prepare(track, true);
}

long long ass_track_map_timestamp_to_frame(ASS_Track *track, long long timestamp)
{
    if (!track || !track->frame_timeline)
        return ASS_FRAME_INVALID;

    struct ass_frame_timeline *timeline = track->frame_timeline;
    if (timeline->timestamps) {
        if (!timeline->n_frames)
            return ASS_FRAME_INVALID;
        if (timestamp < timeline->timestamps[0] ||
            timestamp > timeline->timestamps[timeline->n_frames - 1])
            return ASS_FRAME_INVALID;
        return vfr_frame_for_render(timeline, timestamp);
    }

    if (timeline->frame_rate > 0 && timestamp >= 0)
        return timeline_frame_clamped(timeline, timestamp);

    return ASS_FRAME_INVALID;
}

const ASS_EventFrame *ass_track_get_event_frame_map(ASS_Track *track, int *count)
{
    if (count)
        *count = 0;
    if (!track || !track->frame_timeline)
        return NULL;
    if (ass_timeline_prepare(track, false) < 0)
        return NULL;

    if (count)
        *count = track->n_frame_map;
    return track->frame_map;
}

int ass_track_get_frame_mapping_stats(ASS_Track *track,
                                      ASS_FrameMappingStats *stats)
{
    if (!track || !stats)
        return -1;
    if (track->frame_timeline)
        ass_timeline_prepare(track, false);
    *stats = track->frame_map_stats;
    return 0;
}

void ass_track_reset_frame_mapping_stats(ASS_Track *track)
{
    if (!track)
        return;
    reset_runtime_state(track);
    if (track->frame_timeline) {
        track->frame_timeline->backward_seeks = 0;
        track->frame_timeline->has_last_render_timestamp = false;
    }
    track->frame_map_stats.BackwardSeeks = 0;
}
