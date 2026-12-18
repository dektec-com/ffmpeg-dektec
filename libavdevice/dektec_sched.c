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

#include <string.h>

#include "libavutil/macros.h"

#include "dektec_sched.h"

int ff_dektec_sched_place(int64_t due_ns, int64_t place_ns, int64_t frame_ns,
                          int is_first)
{
    int64_t early = due_ns - place_ns;
    int64_t limit = is_first ? frame_ns / 2 : frame_ns * 5 / 8;

    if (early < -limit)
        return FF_DEKTEC_PLACE_DROP;
    if (early <= limit)
        return FF_DEKTEC_PLACE_TAKE;
    return FF_DEKTEC_PLACE_FILL;
}

void ff_dektec_ref_init(FFDektecRef *ref, int64_t window_ns)
{
    memset(ref, 0, sizeof(*ref));
    ref->part_ns = FFMAX(window_ns / FF_DEKTEC_REF_PARTS, 1);
}

/* The number of the part of the window that a time lies in. Times before 0 count too. */
static int64_t part_of(const FFDektecRef *ref, int64_t now_ns)
{
    int64_t part = now_ns / ref->part_ns;

    return now_ns < 0 && now_ns % ref->part_ns ? part - 1 : part;
}

/* The slot that keeps a part. */
static int slot_of(int64_t part)
{
    return (int)((part % FF_DEKTEC_REF_PARTS + FF_DEKTEC_REF_PARTS) % FF_DEKTEC_REF_PARTS);
}

void ff_dektec_ref_add(FFDektecRef *ref, int64_t now_ns, int64_t diff_ns)
{
    int64_t part = part_of(ref, now_ns);
    int slot = slot_of(part);

    if (!ref->has[slot] || ref->part[slot] != part) {
        ref->has[slot] = 1;
        ref->part[slot] = part;
        ref->smallest[slot] = diff_ns;
    } else {
        ref->smallest[slot] = FFMIN(ref->smallest[slot], diff_ns);
    }
}

int ff_dektec_ref_dropped(FFDektecRef *ref, int64_t frame_ns)
{
    ref->dropped_ns += frame_ns;
    if (ref->dropped_ns < FF_DEKTEC_BEHIND_NS)
        return 0;
    ff_dektec_ref_init(ref, ref->part_ns * FF_DEKTEC_REF_PARTS);
    return 1;
}

void ff_dektec_ref_sent(FFDektecRef *ref)
{
    ref->dropped_ns = 0;
}

int ff_dektec_ref_get(const FFDektecRef *ref, int64_t now_ns, int64_t *ref_ns)
{
    int64_t part = part_of(ref, now_ns);
    int newest = -1, found = 0;

    for (int i = 0; i < FF_DEKTEC_REF_PARTS; i++) {
        if (!ref->has[i])
            continue;
        if (newest < 0 || ref->part[i] > ref->part[newest])
            newest = i;
        if (ref->part[i] > part - FF_DEKTEC_REF_PARTS) {
            *ref_ns = found ? FFMIN(*ref_ns, ref->smallest[i]) : ref->smallest[i];
            found = 1;
        }
    }
    if (!found && newest >= 0) {
        *ref_ns = ref->smallest[newest];
        found = 1;
    }
    return found;
}
