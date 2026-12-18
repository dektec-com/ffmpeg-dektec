/*
 * The timing rules of the DekTec SDI output
 *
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

#ifndef AVDEVICE_DEKTEC_SCHED_H
#define AVDEVICE_DEKTEC_SCHED_H

#include <stdint.h>

/**
 * @file
 * The rules by which the DekTec SDI output decides when a frame goes onto the cable.
 * They use no clock, no thread and no card: every time is an argument, in nanoseconds.
 * So a test can check them.
 *
 * The card sends one frame per frame period. A place is one such period on the cable.
 * A frame is due on the cable at its timestamp plus the reference point plus the delay.
 */

/** What goes into a place on the cable. */
enum FFDektecPlace {
    FF_DEKTEC_PLACE_DROP, ///< the frame is too old: drop it and look at the next frame
    FF_DEKTEC_PLACE_TAKE, ///< the frame goes into the place
    FF_DEKTEC_PLACE_FILL, ///< the frame is not due yet: the place gets a filler frame
};

/**
 * Decide what goes into the place that starts at place_ns, given the oldest frame that
 * waits, which is due at due_ns. frame_ns is the frame period.
 *
 * The first frame after the card started goes into the place that is nearest to its due
 * time: is_first is nonzero, and the frame is taken when it is due within half a frame
 * period of the place. Every later frame follows the frame before it, and is taken when
 * it is due within five eighths of a frame period of the place. The wider limit keeps
 * the output from dropping and filling in turn when the due times lie near the edge of a
 * place. It is not wider, so that a frame is never far from its due time, also when the
 * due times move after the first frame.
 *
 * @return a value of enum FFDektecPlace
 */
int ff_dektec_sched_place(int64_t due_ns, int64_t place_ns, int64_t frame_ns,
                          int is_first);

/** The number of parts that the window of a reference point is divided into. */
#define FF_DEKTEC_REF_PARTS 10

/**
 * When every frame of this long was dropped as too old, the source has fallen behind
 * for good, in nanoseconds.
 */
#define FF_DEKTEC_BEHIND_NS 500000000

/**
 * The reference point of a source that delivers at its own rate.
 *
 * A timestamp is not a time of day. For every image the output knows when it arrived
 * and what its timestamp is. The difference is the same for every frame that is on
 * time, and larger for a frame that arrived late. The reference point is the smallest
 * difference of the last window_ns nanoseconds. It follows the frames that arrive
 * soonest, also when the clock of the source drifts against the clock of the card.
 *
 * A source can fall behind for good, for example when it stood still for a second and
 * then goes on where it stopped. Its frames then all arrive later than the reference
 * point expects, and each is dropped as too old. The window would keep that up until it
 * has passed. So when every frame of FF_DEKTEC_BEHIND_NS in a row was dropped, the
 * reference point starts afresh, from the frames as they arrive then.
 */
typedef struct FFDektecRef {
    int64_t part_ns;                       ///< the length of a part of the window
    int64_t part[FF_DEKTEC_REF_PARTS];     ///< the number of the part in each slot
    int64_t smallest[FF_DEKTEC_REF_PARTS]; ///< the smallest difference of that part
    int has[FF_DEKTEC_REF_PARTS];          ///< whether the slot holds a part
    int64_t dropped_ns;                    ///< the time of the frames dropped in a row
} FFDektecRef;

/** Start a reference point with a window of window_ns nanoseconds. */
void ff_dektec_ref_init(FFDektecRef *ref, int64_t window_ns);

/**
 * Add the difference diff_ns of an image that arrived at now_ns: its arrival time minus
 * its timestamp. now_ns does not go back.
 */
void ff_dektec_ref_add(FFDektecRef *ref, int64_t now_ns, int64_t diff_ns);

/**
 * Tell the reference point that a frame was dropped as too old. frame_ns is the frame
 * period.
 *
 * @return 1 when the source has fallen behind and the reference point started afresh:
 *         it has no value until the next image is added, and the next frame is a first
 *         frame for ff_dektec_sched_place(). Otherwise 0.
 */
int ff_dektec_ref_dropped(FFDektecRef *ref, int64_t frame_ns);

/** Tell the reference point that a frame was sent, which ends a row of dropped frames. */
void ff_dektec_ref_sent(FFDektecRef *ref);

/**
 * Get the reference point at now_ns: the smallest difference of the window that ends
 * there. When no image arrived in the window, it is the smallest difference of the last
 * part in which one did.
 *
 * @return 1 with the reference point in *ref_ns, 0 when no image was added yet
 */
int ff_dektec_ref_get(const FFDektecRef *ref, int64_t now_ns, int64_t *ref_ns);

#endif /* AVDEVICE_DEKTEC_SCHED_H */
