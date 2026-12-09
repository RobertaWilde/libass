#include "config.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ass.h"
#include "ass_timeline.h"
#include "ass_utils.h"

typedef struct {
    const ASS_Event *event;
    long long start;
    long long end;
    int event_id;
    int layer;
    int read_order;
} TimelineItem;

struct ass_timeline {
    ASS_Library *library;
    size_t max_active;
    const ASS_Track *track;

    TimelineItem *items;
    size_t item_count;
    size_t source_event_count;
    long long *tree_max_end;
    size_t tree_size;
    long long latest_end;
    size_t invalid_count;
    size_t overlap_count;
    bool unsorted;

    atomic_llong media_duration;
    atomic_llong cut_time;
    atomic_ullong cut_seq;
    atomic_bool cut_set;
    atomic_flag cut_lock;
};

typedef struct {
    long long time;
    uint64_t generation;
    bool set;
} CutSnapshot;

static long long saturating_end(long long start, long long duration)
{
    if (start >= 0 && duration > LLONG_MAX - start)
        return LLONG_MAX;
    return start + duration;
}

static int compare_items(const void *pa, const void *pb)
{
    const TimelineItem *left_item = pa;
    const TimelineItem *right_item = pb;

    if (left_item->start != right_item->start)
        return left_item->start < right_item->start ? -1 : 1;
    if (left_item->layer != right_item->layer)
        return left_item->layer < right_item->layer ? -1 : 1;
    if (left_item->read_order != right_item->read_order)
        return left_item->read_order < right_item->read_order ? -1 : 1;
    if (left_item->event_id != right_item->event_id)
        return left_item->event_id < right_item->event_id ? -1 : 1;
    return 0;
}

static int build_index(ASS_Timeline *timeline,
                       const ASS_Event *events, size_t event_count,
                       const ASS_Track *track)
{
    if (event_count && !events)
        return -1;
    if (event_count > INT_MAX)
        return -1;
    if (event_count > SIZE_MAX / sizeof(TimelineItem))
        return -1;

    TimelineItem *items = NULL;
    long long *tree = NULL;
    size_t valid_count = 0;
    size_t invalid_count = 0;
    size_t overlap_count = 0;
    long long latest_end = LLONG_MIN;
    bool unsorted = false;

    if (event_count) {
        items = malloc(event_count * sizeof(*items));
        if (!items)
            return -1;

        long long previous_start = LLONG_MIN;
        for (size_t event_index = 0; event_index < event_count;
             event_index++) {
            const ASS_Event *event = events + event_index;
            if (event_index && event->Start < previous_start)
                unsorted = true;
            previous_start = event->Start;

            if (event->Duration <= 0) {
                invalid_count++;
                continue;
            }

            bool overflow = event->Start >= 0 &&
                            event->Duration > LLONG_MAX - event->Start;
            if (overflow)
                invalid_count++;
            long long end = saturating_end(event->Start, event->Duration);

            TimelineItem *item = items + valid_count++;
            item->event = event;
            item->start = event->Start;
            item->end = end;
            item->event_id = (int) event_index;
            item->layer = event->Layer;
            item->read_order = event->ReadOrder;

            if (end > latest_end)
                latest_end = end;
        }

        qsort(items, valid_count, sizeof(*items), compare_items);

        long long covered_until = LLONG_MIN;
        for (size_t item_index = 0; item_index < valid_count;
             item_index++) {
            if (item_index &&
                items[item_index].start < covered_until)
                overlap_count++;
            if (items[item_index].end > covered_until)
                covered_until = items[item_index].end;
        }
    }

    if (valid_count) {
        size_t tree_size = 1;
        while (tree_size < valid_count) {
            if (tree_size > SIZE_MAX / 2) {
                free(items);
                return -1;
            }
            tree_size *= 2;
        }
        if (tree_size > SIZE_MAX / (2 * sizeof(*tree))) {
            free(items);
            return -1;
        }

        tree = malloc(2 * tree_size * sizeof(*tree));
        if (!tree) {
            free(items);
            return -1;
        }

        for (size_t node_index = 0; node_index < 2 * tree_size;
             node_index++)
            tree[node_index] = LLONG_MIN;
        for (size_t item_index = 0; item_index < valid_count; item_index++)
            tree[tree_size + item_index] = items[item_index].end;
        for (size_t node_index = tree_size - 1; node_index;
             node_index--) {
            long long left_end = tree[2 * node_index];
            long long right_end = tree[2 * node_index + 1];
            tree[node_index] =
                left_end > right_end ? left_end : right_end;
        }

        timeline->tree_size = tree_size;
    }

    free(timeline->items);
    free(timeline->tree_max_end);
    timeline->items = items;
    timeline->item_count = valid_count;
    timeline->source_event_count = event_count;
    timeline->tree_max_end = tree;
    timeline->tree_size = valid_count ? timeline->tree_size : 0;
    timeline->latest_end = latest_end;
    timeline->invalid_count = invalid_count;
    timeline->overlap_count = overlap_count;
    timeline->unsorted = unsorted;
    timeline->track = track;

    return 0;
}

static void lock_cut_state(ASS_Timeline *timeline)
{
    while (atomic_flag_test_and_set_explicit(&timeline->cut_lock,
                                             memory_order_acquire)) {
    }
}

static void unlock_cut_state(ASS_Timeline *timeline)
{
    atomic_flag_clear_explicit(&timeline->cut_lock, memory_order_release);
}

static CutSnapshot read_cut_state(const ASS_Timeline *timeline)
{
    CutSnapshot snapshot;

    for (;;) {
        uint64_t before = atomic_load_explicit(&timeline->cut_seq,
                                               memory_order_acquire);
        if (before & 1)
            continue;

        snapshot.time = atomic_load_explicit(&timeline->cut_time,
                                             memory_order_relaxed);
        snapshot.set = atomic_load_explicit(&timeline->cut_set,
                                            memory_order_relaxed);

        uint64_t after = atomic_load_explicit(&timeline->cut_seq,
                                              memory_order_acquire);
        if (after == before) {
            snapshot.generation = after / 2;
            return snapshot;
        }
    }
}

ASS_Timeline *ass_timeline_new(ASS_Library *library, size_t max_active)
{
    ASS_Timeline *timeline = calloc(1, sizeof(*timeline));
    if (!timeline)
        return NULL;

    if (!max_active)
        max_active = ASS_TIMELINE_DEFAULT_MAX_ACTIVE;
    if (max_active > ASS_TIMELINE_ABSOLUTE_MAX_ACTIVE)
        max_active = ASS_TIMELINE_ABSOLUTE_MAX_ACTIVE;

    timeline->library = library;
    timeline->max_active = max_active;
    timeline->latest_end = LLONG_MIN;
    atomic_init(&timeline->media_duration, -1);
    atomic_init(&timeline->cut_time, LLONG_MIN);
    atomic_init(&timeline->cut_seq, 0);
    atomic_init(&timeline->cut_set, false);
    atomic_flag_clear(&timeline->cut_lock);

    return timeline;
}

int ass_timeline_set_events(ASS_Timeline *timeline,
                            const ASS_Event *events, size_t event_count)
{
    if (!timeline)
        return -1;
    return build_index(timeline, events, event_count, NULL);
}

int ass_timeline_set_track(ASS_Timeline *timeline, const ASS_Track *track)
{
    if (!timeline || !track || track->n_events < 0)
        return -1;
    if ((size_t) track->n_events > SIZE_MAX / sizeof(ASS_Event))
        return -1;
    return build_index(timeline, track->events,
                       (size_t) track->n_events, track);
}

int ass_timeline_set_media_duration(ASS_Timeline *timeline,
                                    long long duration)
{
    if (!timeline)
        return -1;
    if (duration < 0)
        duration = -1;
    atomic_store_explicit(&timeline->media_duration, duration,
                          memory_order_release);
    return 0;
}

uint64_t ass_timeline_notify_cut(ASS_Timeline *timeline,
                                 long long timestamp)
{
    if (!timeline)
        return 0;

    lock_cut_state(timeline);
    uint64_t sequence = atomic_load_explicit(&timeline->cut_seq,
                                             memory_order_relaxed);
    atomic_store_explicit(&timeline->cut_seq, sequence + 1,
                          memory_order_relaxed);
    atomic_thread_fence(memory_order_release);

    bool set = atomic_load_explicit(&timeline->cut_set,
                                    memory_order_relaxed);
    long long current = atomic_load_explicit(&timeline->cut_time,
                                             memory_order_relaxed);
    if (!set || timestamp > current)
        current = timestamp;

    atomic_store_explicit(&timeline->cut_time, current,
                          memory_order_relaxed);
    atomic_store_explicit(&timeline->cut_set, true, memory_order_relaxed);
    atomic_store_explicit(&timeline->cut_seq, sequence + 2,
                          memory_order_release);
    unlock_cut_state(timeline);

    return (sequence + 2) / 2;
}

void ass_timeline_reset_cut(ASS_Timeline *timeline)
{
    if (!timeline)
        return;

    lock_cut_state(timeline);
    uint64_t sequence = atomic_load_explicit(&timeline->cut_seq,
                                             memory_order_relaxed);
    atomic_store_explicit(&timeline->cut_seq, sequence + 1,
                          memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&timeline->cut_time, LLONG_MIN,
                          memory_order_relaxed);
    atomic_store_explicit(&timeline->cut_set, false, memory_order_relaxed);
    atomic_store_explicit(&timeline->cut_seq, sequence + 2,
                          memory_order_release);
    unlock_cut_state(timeline);
}

const ASS_Track *ass_timeline_get_track(const ASS_Timeline *timeline)
{
    return timeline ? timeline->track : NULL;
}

size_t ass_timeline_get_event_count(const ASS_Timeline *timeline)
{
    return timeline ? timeline->source_event_count : 0;
}

static size_t lower_bound_start(const TimelineItem *items, size_t count,
                                long long timestamp)
{
    size_t first = 0;
    size_t length = count;
    while (length) {
        size_t half = length / 2;
        size_t middle = first + half;
        if (items[middle].start < timestamp) {
            first = middle + 1;
            length -= half + 1;
        } else {
            length = half;
        }
    }
    return first;
}

static size_t upper_bound_start(const TimelineItem *items, size_t count,
                                long long timestamp)
{
    size_t first = 0;
    size_t length = count;
    while (length) {
        size_t half = length / 2;
        size_t middle = first + half;
        if (items[middle].start <= timestamp) {
            first = middle + 1;
            length -= half + 1;
        } else {
            length = half;
        }
    }
    return first;
}

static void query_subtree(const ASS_Timeline *timeline, size_t node,
                          size_t left, size_t right,
                          size_t lower, size_t upper, long long now,
                          ASS_TimelineEntry *entries, size_t limit,
                          size_t *found, bool *truncated)
{
    if (*truncated || right < lower || left >= upper)
        return;
    if (timeline->tree_max_end[node] <= now)
        return;
    if (left == right) {
        if (left >= timeline->item_count)
            return;

        const TimelineItem *item = timeline->items + left;
        if (item->start > now || item->end <= now)
            return;

        if (*found >= limit) {
            (*found)++;
            *truncated = true;
            return;
        }

        ASS_TimelineEntry *entry = entries + *found;
        entry->event = item->event;
        entry->event_id = item->event_id;
        entry->Start = item->start;
        entry->End = item->end;
        entry->Layer = item->layer;
        entry->ReadOrder = item->read_order;
        (*found)++;
        return;
    }

    size_t middle = left + (right - left) / 2;
    query_subtree(timeline, 2 * node + 1, middle + 1, right,
                  lower, upper, now, entries, limit, found, truncated);
    query_subtree(timeline, 2 * node, left, middle,
                  lower, upper, now, entries, limit, found, truncated);
}

size_t ass_timeline_query(ASS_Timeline *timeline, long long now,
                          ASS_TimelineEntry *entries, size_t capacity,
                          ASS_TimelineDecision *decision)
{
    ASS_TimelineDecision local;
    memset(&local, 0, sizeof(local));
    local.now = now;
    local.media_duration = -1;

    if (!timeline) {
        if (decision)
            *decision = local;
        return 0;
    }

    long long media_duration = atomic_load_explicit(&timeline->media_duration,
                                                    memory_order_acquire);
    local.media_duration = media_duration;

    CutSnapshot cut = read_cut_state(timeline);
    local.cut_time = cut.time;
    local.cut_generation = cut.generation;

    if (timeline->invalid_count) {
        local.invalid_event_count = timeline->invalid_count;
        local.status |= ASS_TIMELINE_STATUS_INVALID_EVENTS;
    }
    if (timeline->overlap_count) {
        local.overlap_count = timeline->overlap_count;
        local.status |= ASS_TIMELINE_STATUS_OVERLAPPING_EVENTS;
    }
    if (timeline->unsorted)
        local.status |= ASS_TIMELINE_STATUS_UNSORTED_EVENTS;
    if (media_duration >= 0 && timeline->latest_end > media_duration)
        local.status |= ASS_TIMELINE_STATUS_EVENTS_AFTER_MEDIA;

    bool cut_active = cut.set && now >= cut.time;
    if (cut_active)
        local.status |= ASS_TIMELINE_STATUS_CUT_ACTIVE;

    if (media_duration >= 0 && now >= media_duration) {
        local.status |= ASS_TIMELINE_STATUS_AFTER_MEDIA;
        if (decision)
            *decision = local;
        return 0;
    }

    size_t limit = timeline->max_active;
    if (capacity < limit)
        limit = capacity;
    if (!entries)
        limit = 0;

    size_t returned = 0;
    if (timeline->item_count && timeline->tree_size) {
        long long start_floor = cut_active ? cut.time : LLONG_MIN;
        size_t lower = lower_bound_start(timeline->items,
                                         timeline->item_count, start_floor);
        size_t upper = upper_bound_start(timeline->items,
                                         timeline->item_count, now);
        if (lower < upper) {
            size_t found = 0;
            bool truncated = false;
            query_subtree(timeline, 1, 0, timeline->tree_size - 1,
                          lower, upper, now, entries, limit,
                          &found, &truncated);
            returned = found < limit ? found : limit;
            local.active_count = found;
            if (truncated) {
                local.status |= ASS_TIMELINE_STATUS_TRUNCATED;
                local.active_count = limit + 1;
            }
        }
    }

    for (size_t entry_index = 0; entry_index < returned / 2;
         entry_index++) {
        ASS_TimelineEntry tmp = entries[entry_index];
        entries[entry_index] = entries[returned - entry_index - 1];
        entries[returned - entry_index - 1] = tmp;
    }

    local.returned_count = returned;
    if (decision)
        *decision = local;
    return returned;
}

void ass_timeline_free(ASS_Timeline *timeline)
{
    if (!timeline)
        return;
    free(timeline->items);
    free(timeline->tree_max_end);
    free(timeline);
}
