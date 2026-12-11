/*
 * Self-contained checks for the layout-integrity math introduced to keep
 * multilingual subtitles inside the frame at any scale.  The production
 * logic lives inline in ass_render.c; the formulas under test are mirrored
 * here so the geometry decisions can be validated without FreeType.
 */

#include <math.h>
#include <stdio.h>

#define FFMIN(a, b) ((a) < (b) ? (a) : (b))
#define FFMAX(a, b) ((a) > (b) ? (a) : (b))

#define ASS_FIT_MIN_SCALE 0.1

/* Mirror of the shrink-to-fit factor chosen in render_event_once(). */
static double fit_factor(double content_w, double content_h,
                         double text_w, double text_h,
                         double current_scale)
{
    double factor = 1.0;
    if (content_w > 0 && text_w > content_w)
        factor = FFMIN(factor, content_w / text_w);
    if (content_h > 0 && text_h > content_h)
        factor = FFMIN(factor, content_h / text_h);
    if (factor < 1.0)
        factor = FFMAX(factor, ASS_FIT_MIN_SCALE / current_scale);
    return factor;
}

/*
 * Mirror of the emergency-break predicate in wrap_lines_naive(): a glyph
 * overflows the line and no earlier break opportunity exists, so it must
 * start a new line rather than running past the content width.
 */
static int needs_emergency_break(double line_length, double max_width,
                                 int last_breakable, int glyph_index,
                                 int line_start)
{
    return line_length >= max_width && last_breakable < 0 &&
           glyph_index > 0 && glyph_index > line_start;
}

static int check(const char *name, int ok)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
    return ok ? 0 : 1;
}

int main(void)
{
    int failures = 0;

    // Text that fits must never be shrunk (keeps the 1.2x budget: no work).
    failures += check("fitting text is untouched",
                      fit_factor(1920, 1080, 800, 60, 1.0) == 1.0);

    // Horizontally overflowing text (e.g. long unspaced token) is scaled
    // down to exactly the content width.
    double f = fit_factor(1000, 1000, 2000, 50, 1.0);
    failures += check("horizontal overflow shrinks to fit",
                      fabs(f - 0.5) < 1e-9);

    // A 3x font scale overflowing vertically is reduced enough to fit.
    f = fit_factor(1000, 400, 200, 1200, 1.0);
    failures += check("vertical overflow shrinks to fit",
                      fabs(f - (400.0 / 1200.0)) < 1e-9);

    // The combined factor must never shrink below the hard floor, even for
    // pathologically large text.
    f = fit_factor(100, 100, 1e9, 1e9, 1.0);
    failures += check("scale is bounded by the minimum floor",
                      f >= ASS_FIT_MIN_SCALE - 1e-12);

    // Repeated application converges monotonically toward the floor and
    // never overshoots, simulating the bounded two-attempt render loop.
    double scale = 1.0;
    for (int i = 0; i < 5; i++) {
        double next = scale * fit_factor(100, 100, 1e6, 1e6, scale);
        if (!(next <= scale && next >= ASS_FIT_MIN_SCALE - 1e-12)) {
            failures++;
            break;
        }
        scale = next;
    }
    failures += check("iterated scaling stays monotonic and bounded",
                      scale >= ASS_FIT_MIN_SCALE - 1e-12);

    // Emergency wrapping: overflow with no break point forces a break.
    failures += check("emergency break triggers on unspaced overflow",
                      needs_emergency_break(1200, 1000, -1, 8, 0));

    // No emergency break when a normal break opportunity already exists.
    failures += check("normal break suppresses emergency break",
                      !needs_emergency_break(1200, 1000, 5, 8, 0));

    // No emergency break while the line still fits.
    failures += check("fitting line never force-breaks",
                      !needs_emergency_break(900, 1000, -1, 8, 0));

    if (failures) {
        printf("FAIL: %d layout check(s) failed\n", failures);
        return 1;
    }
    printf("PASS: all layout-integrity checks\n");
    return 0;
}
