/*
 * Tests of the pairing of images and data into SDI frames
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

/*
 * Tests the pairing with images, data packets and audio in the orders in which a
 * program can hand them to a muxer. The data stream is not interleaved with the video,
 * so data can arrive after later images. The test prints each frame as it is taken,
 * with the data packets it got and the number of packets that were late.
 *
 * The frame rate is 25 Hz and the time base is 1/25. A data packet holds one byte, its
 * name. A frame's audio is 1920 samples of silence, in one channel of 4 bytes.
 */

#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "libavcodec/packet.h"
#include "libavutil/error.h"
#include "libavutil/macros.h"
#include "libavformat/sdipair.h"

#define SAMPLE_SIZE 4
#define FRAME_SAMPLES 1920

static const AVRational time_base = { 1, 25 };

static int add_video(SdiPair *pair, AVPacket *pkt, int64_t frame)
{
    pkt->pts = pkt->dts = frame;
    return ff_sdi_pair_add_video(pair, pkt, time_base);
}

static int add_data(SdiPair *pair, AVPacket *pkt, int64_t frame, char name)
{
    // The pairing still holds references to earlier packets that share this buffer
    int ret = av_packet_make_writable(pkt);

    if (ret < 0)
        return ret;
    pkt->pts = pkt->dts = frame;
    pkt->data[0] = name;
    return ff_sdi_pair_add_data(pair, pkt, time_base);
}

static int add_audio(SdiPair *pair, AVPacket *pkt, int64_t frame)
{
    pkt->pts = pkt->dts = frame;
    return ff_sdi_pair_add_audio(pair, pkt, time_base);
}

/* Take and print every frame that is ready. flush is passed to ff_sdi_pair_ready(). */
static int take(SdiPair *pair, AVPacket *video, AVPacket *data, int flush,
                uint8_t *samples, int nb_samples)
{
    while (ff_sdi_pair_ready(pair, nb_samples, flush) > 0) {
        int ret = ff_sdi_pair_take(pair, video, samples, nb_samples);
        if (ret < 0)
            return ret;
        printf("frame %"PRId64":", video->pts);
        av_packet_unref(video);
        while (ff_sdi_pair_take_data(pair, data) > 0) {
            printf(" %c", data->data[0]);
            av_packet_unref(data);
        }
        printf(", late %d\n", ff_sdi_pair_data_late(pair));
    }
    return 0;
}

/*
 * One step of a test. what says what the step does:
 *  'v'  add the image of frame
 *  'd'  add a data packet of frame, with the given name
 *  'a'  add the audio of frame
 *  't'  take the frames that are ready (SDI_PAIR_WAIT)
 *  'u'  take the frames whose audio is there (SDI_PAIR_DATA_DUE)
 *  'f'  take all frames (SDI_PAIR_FLUSH)
 */
struct Step {
    char what;
    int64_t frame;
    char name;
};

static int run(const char *title, const struct Step *steps, int nb_steps, int audio,
               int max_images)
{
    static uint8_t samples[FRAME_SAMPLES * SAMPLE_SIZE];
    const int nb_samples = audio ? FRAME_SAMPLES : 0;
    SdiPair *pair = ff_sdi_pair_alloc((AVRational){ 25, 1 }, audio ? SAMPLE_SIZE : 0);
    AVPacket *pkt = av_packet_alloc();
    AVPacket *sound = av_packet_alloc();
    AVPacket *video = av_packet_alloc();
    AVPacket *data = av_packet_alloc();
    int ret = AVERROR(ENOMEM);

    printf("%s\n", title);
    if (!pair || !pkt || !sound || !video || !data || av_new_packet(pkt, 1) < 0 ||
        av_new_packet(sound, sizeof(samples)) < 0)
        goto end;
    memset(sound->data, 0, sound->size);
    ret = ff_sdi_pair_expect_data(pair, max_images, 0);
    for (int i = 0; ret >= 0 && i < nb_steps; i++) {
        const struct Step *s = &steps[i];
        switch (s->what) {
        case 'v': ret = add_video(pair, pkt, s->frame); break;
        case 'd': ret = add_data(pair, pkt, s->frame, s->name); break;
        case 'a': ret = add_audio(pair, sound, s->frame); break;
        case 't': ret = take(pair, video, data, SDI_PAIR_WAIT, samples, nb_samples); break;
        case 'u': ret = take(pair, video, data, SDI_PAIR_DATA_DUE, samples, nb_samples);
                  break;
        case 'f': ret = take(pair, video, data, SDI_PAIR_FLUSH, samples, nb_samples); break;
        }
    }
end:
    av_packet_free(&pkt);
    av_packet_free(&sound);
    av_packet_free(&video);
    av_packet_free(&data);
    ff_sdi_pair_free(&pair);
    return ret;
}

#define RUN(title, steps, audio, max_images) \
    run(title, steps, sizeof(steps) / sizeof(steps[0]), audio, max_images)

/*
 * One part of the stream that run_stream() feeds:
 *  until  the part ends before this frame number
 *  every  a frame has data when its number is a multiple of this
 *  lag    the data arrives after the images of this many later frames; -1 means that
 *         it arrives before the frame's own image
 */
struct Part {
    int until;
    int every;
    int lag;
};

static const struct Part *part_of(const struct Part *parts, int frame)
{
    while (frame >= parts->until)
        parts++;
    return parts;
}

/*
 * Feed the pairing a long stream without audio and take each frame as soon as it is
 * ready. parts describes the stream; the last part ends it. A frame waits for its data
 * at most until the pairing holds eight images, and adapt is passed to
 * ff_sdi_pair_expect_data().
 *
 * For each part this prints the smallest and largest number of images that the pairing
 * held when a frame was taken, counting the frame's own, and the number of late
 * packets.
 */
static int run_stream(const char *title, const struct Part *parts, int adapt)
{
    SdiPair *pair = ff_sdi_pair_alloc((AVRational){ 25, 1 }, 0);
    AVPacket *pkt = av_packet_alloc();
    AVPacket *video = av_packet_alloc();
    AVPacket *data = av_packet_alloc();
    const struct Part *last = parts;
    int ret = AVERROR(ENOMEM);
    int end, from = 0, min = INT_MAX, max = 0, late = 0;

    while (last[1].until)
        last++;
    end = last->until;
    printf("%s\n", title);
    if (!pair || !pkt || !video || !data || av_new_packet(pkt, 1) < 0)
        goto end;
    ret = ff_sdi_pair_expect_data(pair, SDI_PAIR_AUDIO_IMAGES, adapt);
    for (int f = 0; ret >= 0 && f < end + SDI_PAIR_MAX_IMAGES; f++) {
        const struct Part *p;

        // Add, in this order: the data of frame f if it arrives before its image, the
        // image of frame f, and the data of earlier frames that arrives after this image
        if (f < end && (p = part_of(parts, f))->lag < 0 && f % p->every == 0)
            ret = add_data(pair, pkt, f, 'a');
        if (ret >= 0 && f < end)
            ret = add_video(pair, pkt, f);
        for (int g = FFMAX(f - SDI_PAIR_MAX_IMAGES, 0); ret >= 0 && g <= f && g < end; g++)
            if ((p = part_of(parts, g))->lag == f - g && g % p->every == 0)
                ret = add_data(pair, pkt, g, 'a');
        while (ret >= 0 && ff_sdi_pair_ready(pair, 0, f < end ? SDI_PAIR_WAIT :
                                                               SDI_PAIR_FLUSH) > 0) {
            int held;

            ret = ff_sdi_pair_take(pair, video, NULL, 0);
            if (ret < 0)
                break;
            while (video->pts >= part_of(parts, from)->until) {
                printf("frames %d to %d: behind %d to %d images, %d packets late\n", from,
                       part_of(parts, from)->until - 1, min, max, late);
                from = part_of(parts, from)->until;
                min = INT_MAX;
                max = late = 0;
            }
            held = (int)(FFMIN(f, end - 1) - video->pts) + 1;
            min = FFMIN(min, held);
            max = FFMAX(max, held);
            av_packet_unref(video);
            while (ff_sdi_pair_take_data(pair, data) > 0)
                av_packet_unref(data);
            late += ff_sdi_pair_data_late(pair);
        }
    }
    late += ff_sdi_pair_data_late(pair);
    printf("frames %d to %d: behind %d to %d images, %d packets late\n", from, end - 1,
           min, max, late);
end:
    av_packet_free(&pkt);
    av_packet_free(&video);
    av_packet_free(&data);
    ff_sdi_pair_free(&pair);
    return ret;
}

int main(void)
{
    // The data arrives before its image, as in an interleaved stream
    static const struct Step in_order[] = {
        { 'd', 0, 'a' }, { 'd', 0, 'b' }, { 'v', 0 }, { 't' },
        { 'd', 1, 'c' }, { 'v', 1 }, { 't' },
        { 'd', 2, 'd' }, { 'v', 2 }, { 't' }, { 'f' },
    };
    // The last packets of frame 0 arrive after the images of frames 1 and 2
    static const struct Step overtaken[] = {
        { 'd', 0, 'a' }, { 'v', 0 }, { 't' }, { 'v', 1 }, { 't' }, { 'v', 2 }, { 't' },
        { 'd', 0, 'b' }, { 'd', 0, 'c' }, { 't' },
        { 'd', 1, 'd' }, { 'd', 2, 'e' }, { 't' }, { 'f' },
    };
    // The data arrives far too late. Frame 0 is taken without data once the pairing
    // holds eight images, and the data that arrives afterwards is late.
    static const struct Step far_behind[] = {
        { 'v', 0 }, { 'v', 1 }, { 'v', 2 }, { 'v', 3 }, { 'v', 4 }, { 'v', 5 },
        { 'v', 6 }, { 't' }, { 'v', 7 }, { 't' },
        { 'd', 0, 'a' }, { 'd', 1, 'b' }, { 'd', 2, 'c' }, { 't' }, { 'f' },
    };
    // The caller cannot wait, and flushes a frame before its data arrives
    static const struct Step flushed[] = {
        { 'd', 0, 'a' }, { 'v', 0 }, { 'v', 1 }, { 't' }, { 'f' }, { 'd', 1, 'b' },
        { 'v', 2 }, { 'd', 3, 'c' }, { 't' }, { 'f' },
    };
    // With SDI_PAIR_DATA_DUE the caller takes a frame without waiting for its data,
    // but not before the frame has its audio
    static const struct Step data_due[] = {
        { 'd', 0, 'a' }, { 'v', 0 }, { 'u' }, { 'a', 0 }, { 't' }, { 'u' },
        { 'v', 1 }, { 'a', 1 }, { 'd', 1, 'b' }, { 't' }, { 'u' }, { 'd', 1, 'c' },
        { 'v', 2 }, { 'a', 2 }, { 'd', 3, 'd' }, { 't' }, { 'f' },
    };
    // A frame waits for its data until the pairing holds three images:
    //  - Frame 0 is taken without data when the image of frame 2 arrives. Its data
    //    arrives after that and is late.
    //  - Frame 1 has its data in time.
    //  - Frame 2 stops waiting for its data when the image of frame 4 arrives, but
    //    still waits for its audio.
    static const struct Step wait_three[] = {
        { 'a', 0 }, { 'v', 0 }, { 't' }, { 'a', 1 }, { 'v', 1 }, { 't' },
        { 'v', 2 }, { 't' }, { 'd', 0, 'a' }, { 'd', 1, 'b' }, { 'v', 3 }, { 't' },
        { 'v', 4 }, { 't' }, { 'a', 2 }, { 't' }, { 'f' },
    };
    // A frame waits for its data until the pairing holds twelve images, and the caller
    // uses SDI_PAIR_DATA_DUE. A frame whose audio does not arrive is taken with
    // silence when the pairing holds eight images, as it is without a data stream.
    static const struct Step audio_cap[] = {
        { 'v', 0 }, { 'v', 1 }, { 'v', 2 }, { 'v', 3 }, { 'v', 4 }, { 'v', 5 },
        { 'v', 6 }, { 't' }, { 'u' }, { 'v', 7 }, { 't' }, { 'u' }, { 'f' },
    };
    // A stream in four stages:
    //  1. Every frame has data, with a lag of 3.
    //  2. One frame in ten has data, with the same lag.
    //  3. The data arrives before its image, for longer than two periods, so that the
    //     pairing forgets the lag of 3.
    //  4. One frame has data with a lag of 2. An adapting pairing no longer waits, so
    //     this packet is late.
    static const struct Part stream[] = {
        { 40, 1, 3 }, { 80, 10, 3 }, { 1600, 10, -1 }, { 2300, 10, -1 }, { 2301, 1, 2 },
        { 2400, 10, -1 }, { 0 },
    };
    // One frame in 800 has data, with a lag of alternately 2 and 1. A period runs on
    // until 16 frames have had data, so the pairing keeps the lag of 2 and no packet
    // is late.
    static struct Part seldom[25];

    for (int i = 0; i < 24; i++)
        seldom[i] = (struct Part){ 800 * (i + 1), 800, 2 - i % 2 };

    if (RUN("in order", in_order, 0, SDI_PAIR_AUDIO_IMAGES) < 0 ||
        RUN("overtaken", overtaken, 0, SDI_PAIR_AUDIO_IMAGES) < 0 ||
        RUN("far behind", far_behind, 0, SDI_PAIR_AUDIO_IMAGES) < 0 ||
        RUN("flushed", flushed, 0, SDI_PAIR_AUDIO_IMAGES) < 0 ||
        RUN("data due", data_due, 1, SDI_PAIR_AUDIO_IMAGES) < 0 ||
        RUN("wait three", wait_three, 1, 3) < 0 ||
        RUN("audio cap", audio_cap, 1, 12) < 0 ||
        run_stream("stream, not adapting", stream, 0) < 0 ||
        run_stream("stream, adapting", stream, 1) < 0 ||
        run_stream("seldom, adapting", seldom, 1) < 0)
        return 1;
    return 0;
}
