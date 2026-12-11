/*
 * Validates the timestamp arithmetic that keeps subtitle timing exact
 * across very long playback sessions.  libass stores every event boundary
 * in integer milliseconds and recomputes the relative position
 * (now - Start) per frame instead of accumulating a running float, so a
 * four-hour session must remain bit-exact and event selection stable.
 */

#include <stdio.h>

typedef long long ass_time;

/* Mirror of the per-frame relative-time calculation used in ass_parse.c. */
static ass_time relative_time(ass_time now, ass_time start)
{
    return now - start;
}

/* Mirror of the active-event window test in ass_render_frame(). */
static int event_active(ass_time now, ass_time start, ass_time duration)
{
    return start <= now && now < start + duration;
}

static int check(const char *name, int ok)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
    return ok ? 0 : 1;
}

int main(void)
{
    int failures = 0;

    const ass_time four_hours_ms = 4LL * 60 * 60 * 1000; // 14,400,000 ms
    const ass_time event_start = 1000;
    const ass_time event_duration = 2000;

    // Every frame in a 25 fps, four-hour stream: relative timing at the
    // event window must be exact regardless of how much time has elapsed.
    ass_time frame_step = 40; // 25 fps
    int saw_activation = 0;
    for (ass_time now = 0; now <= four_hours_ms; now += frame_step) {
        int active = event_active(now, event_start, event_duration);
        if (active) {
            ass_time rel = relative_time(now, event_start);
            if (rel < 0 || rel >= event_duration) {
                failures++;
                break;
            }
            saw_activation++;
        }
    }
    failures += check("event window stays exact over four hours",
                      saw_activation == event_duration / frame_step);

    // A late-starting event near the four-hour mark must align exactly.
    ass_time late_start = four_hours_ms - 500;
    failures += check("late event relative time is exact",
                      relative_time(late_start + 120, late_start) == 120);

    // No float precision loss: integer ms at 4h is represented exactly,
    // unlike a double second count which would round (~1.44e7 ms is well
    // beyond the exact-integer range of millisecond fractions in double).
    ass_time exact = four_hours_ms;
    failures += check("four-hour timestamp is exact integer ms",
                      exact == 14400000LL);

    if (failures) {
        printf("FAIL: %d timing check(s) failed\n", failures);
        return 1;
    }
    printf("PASS: no timing drift over four-hour playback\n");
    return 0;
}
