/*
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

/*
 * Tests the timing rules of the DekTec SDI output: what goes into a place on the cable,
 * and the reference point of a source.
 */

#include <inttypes.h>
#include <stdio.h>

#include "libavdevice/dektec_sched.c"

#define MS 1000000LL
#define FRAME (40 * MS)

static const char *const place_names[] = { "drop", "take", "fill" };

/* Print the decision for frames that are due a number of tenths of a frame period
 * before or after the place. */
static void test_place(void)
{
    static const int tenths[] = { -15, -10, -7, -6, -5, 0, 5, 6, 7, 10, 15 };

    printf("due after the place, in frames; the first frame; a later frame\n");
    for (int i = 0; i < FF_ARRAY_ELEMS(tenths); i++) {
        int64_t due = 1000 * MS + tenths[i] * FRAME / 10;

        printf("%5.1f  %s  %s\n", tenths[i] / 10.0,
               place_names[ff_dektec_sched_place(due, 1000 * MS, FRAME, 1)],
               place_names[ff_dektec_sched_place(due, 1000 * MS, FRAME, 0)]);
    }
}

/*
 * Send frames of a source whose frame period is source_ns to a card whose frame period
 * is FRAME, for a number of places. The first frame is due start_ns after the first
 * place. Every frame has arrived when its place comes. Print how many frames were
 * dropped and how many places were filled, the range of how far a frame was from its
 * due time, and whether a drop and a fill ever came one after the other.
 */
static void test_drift(const char *title, int64_t source_ns, int64_t start_ns, int places)
{
    int64_t frame = 0, drops = 0, fills = 0, taken = 0;
    int64_t early_min = INT64_MAX, early_max = INT64_MIN;
    int is_first = 1, last = FF_DEKTEC_PLACE_TAKE, in_turn = 0;

    for (int place = 0; place < places; place++) {
        int64_t place_ns = place * FRAME;

        for (;;) {
            int64_t due = start_ns + frame * source_ns;
            int what = ff_dektec_sched_place(due, place_ns, FRAME, is_first);

            if (what != FF_DEKTEC_PLACE_TAKE && last != FF_DEKTEC_PLACE_TAKE &&
                what != last)
                in_turn = 1;
            last = what;
            if (what == FF_DEKTEC_PLACE_DROP) {
                drops++;
                frame++;
                continue;
            }
            if (what == FF_DEKTEC_PLACE_TAKE) {
                early_min = FFMIN(early_min, due - place_ns);
                early_max = FFMAX(early_max, due - place_ns);
                taken++;
                frame++;
                is_first = 0;
            } else {
                fills++;
            }
            break;
        }
    }
    printf("%s: taken %"PRId64", dropped %"PRId64", filled %"PRId64", due %.1f to %.1f ms "
           "after the place, drop and fill in turn: %s\n", title, taken, drops, fills,
           early_min / (double)MS, early_max / (double)MS, in_turn ? "yes" : "no");
}

/*
 * Send the frames of a source as the output does, with a delay of 240 ms and a reserve
 * of 120 ms. Frame k has the timestamp k frame periods. The source stands still for a
 * second before frame stop_at. After that it either delivers the frames it held back
 * at once, and goes on at its old times, or it goes on a second later than before.
 * Each of the first late_frames frames arrives 30 ms later after its timestamp than the
 * next one. The card's grid lies grid_ns off the source's.
 *
 * Print what happened to the frames, and how long after it arrived a frame started on
 * the cable, before the stop and for the last 100 frames.
 */
static void test_stop(const char *title, int stop_at, int catches_up, int late_frames,
                      int64_t grid_ns)
{
#define ARRIVAL(k) ((k) < late_frames ? (k) * FRAME + (late_frames - (k)) * 30 * MS : \
                    (k) < stop_at ? (k) * FRAME : catches_up ? \
                    FFMAX((k) * FRAME, stop_at * FRAME + 1000 * MS) : \
                    (k) * FRAME + 1000 * MS)
    const int nb_frames = 600;
    const int64_t delay = 240 * MS, reserve = 120 * MS;
    int64_t before_min = INT64_MAX, before_max = INT64_MIN;
    int64_t after_min = INT64_MAX, after_max = INT64_MIN;
    int arrived = 0, oldest = 0, is_first = 1;
    int taken = 0, drops = 0, fills = 0, behind = 0;
    FFDektecRef ref;

    ff_dektec_ref_init(&ref, 10000 * MS);
    for (int place = 0; oldest < nb_frames; place++) {
        // A place is filled the reserve before it starts
        int64_t place_ns = place * FRAME + grid_ns;
        int64_t now = place_ns - reserve;
        int what = FF_DEKTEC_PLACE_FILL;

        for (; arrived < nb_frames && ARRIVAL(arrived) <= now; arrived++)
            ff_dektec_ref_add(&ref, ARRIVAL(arrived), ARRIVAL(arrived) - arrived * FRAME);
        while (oldest < arrived) {
            int64_t value;

            if (!ff_dektec_ref_get(&ref, now, &value))
                break;
            what = ff_dektec_sched_place(oldest * FRAME + value + delay, place_ns, FRAME,
                                         is_first);
            if (what != FF_DEKTEC_PLACE_DROP)
                break;
            drops++;
            oldest++;
            if (ff_dektec_ref_dropped(&ref, FRAME)) {
                // The next frame goes into the place nearest to its new due time
                is_first = 1;
                behind++;
            }
            what = FF_DEKTEC_PLACE_FILL;
        }
        if (what == FF_DEKTEC_PLACE_TAKE) {
            int64_t waited = place_ns - ARRIVAL(oldest);

            if (oldest >= late_frames && oldest < stop_at && oldest < nb_frames - 100) {
                before_min = FFMIN(before_min, waited);
                before_max = FFMAX(before_max, waited);
            } else if (oldest >= nb_frames - 100) {
                after_min = FFMIN(after_min, waited);
                after_max = FFMAX(after_max, waited);
            }
            ff_dektec_ref_sent(&ref);
            is_first = 0;
            taken++;
            oldest++;
        } else {
            fills++;
        }
    }
    printf("%s: taken %d, dropped %d, filled %d, fell behind %d times, on the cable "
           "%.0f to %.0f ms after arrival before the stop and %.0f to %.0f ms at the "
           "end\n", title, taken, drops, fills, behind, before_min / (double)MS,
           before_max / (double)MS, after_min / (double)MS, after_max / (double)MS);
#undef ARRIVAL
}

/* Print the reference point at a time, in ms. */
static void print_ref(const FFDektecRef *ref, int64_t now_ms)
{
    int64_t value;

    if (ff_dektec_ref_get(ref, now_ms * MS, &value))
        printf("at %5"PRId64" ms: %.1f ms\n", now_ms, value / (double)MS);
    else
        printf("at %5"PRId64" ms: none\n", now_ms);
}

static void test_ref(void)
{
    FFDektecRef ref;

    // A window of one second, in parts of 100 ms
    ff_dektec_ref_init(&ref, 1000 * MS);
    printf("before any image\n");
    print_ref(&ref, 0);

    // The first images arrive late, and the later ones sooner after their timestamps
    printf("images that arrive late at the start\n");
    for (int i = 0; i < 10; i++) {
        int64_t now = i * 40 * MS;

        ff_dektec_ref_add(&ref, now, (i < 4 ? 200 - 40 * i : 36) * MS + i % 3 * MS);
        if (i == 0 || i == 3 || i == 9)
            print_ref(&ref, i * 40);
    }

    // A source whose clock is slower than the card's: every image arrives 0.1 ms later
    // after its timestamp than the one before. The reference point follows it one
    // window later.
    printf("a source that is slower than the card\n");
    for (int i = 10; i < 110; i++) {
        ff_dektec_ref_add(&ref, i * 40 * MS, 36 * MS + (i - 10) * MS / 10);
        if (i % 25 == 9)
            print_ref(&ref, i * 40);
    }

    // No image for longer than the window: the last part with an image counts
    printf("after a silence\n");
    print_ref(&ref, 4360 + 900);
    print_ref(&ref, 4360 + 5000);

    // A time before 0
    ff_dektec_ref_init(&ref, 1000 * MS);
    ff_dektec_ref_add(&ref, -250 * MS, 7 * MS);
    ff_dektec_ref_add(&ref, -50 * MS, 9 * MS);
    printf("times before 0\n");
    print_ref(&ref, -40);
    print_ref(&ref, 700);
    print_ref(&ref, 800);
}

int main(void)
{
    test_place();
    // The clocks of a source and a card differ by a part in ten thousand here, far more
    // than they do, so that a few thousand places show a drop or a fill
    test_drift("equal clocks, due 0.3 frame after a place", FRAME, 12 * MS, 20000);
    test_drift("equal clocks, due 0.6 frame after a place", FRAME, 24 * MS, 20000);
    test_drift("equal clocks, the first frames too old", FRAME, -130 * MS, 20000);
    test_drift("a source that is faster", FRAME - FRAME / 10000, 0, 30000);
    test_drift("a source that is slower", FRAME + FRAME / 10000, 0, 30000);
    test_stop("a source that never stops", 100000, 0, 0, 7 * MS);
    test_stop("a source that stops and delivers what it held back", 200, 1, 0, 7 * MS);
    test_stop("a source that stops and goes on where it stopped", 200, 0, 0, 7 * MS);
    // The due times move after the first frame went out. Without the limit of five
    // eighths of a frame the frames stay 270 and 275 ms behind their arrival.
    test_stop("first frames that arrive late, grid 25 ms off", 100000, 0, 10, 25 * MS);
    test_stop("first frames that arrive late, grid 30 ms off", 100000, 0, 10, 30 * MS);
    test_stop("first frames that arrive late, grid 35 ms off", 100000, 0, 10, 35 * MS);
    test_ref();
    return 0;
}
