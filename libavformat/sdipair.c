/*
 * Pairing of images and audio into SDI frames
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

#include <limits.h>
#include <string.h>

#include "libavutil/avutil.h"
#include "libavutil/error.h"
#include "libavutil/fifo.h"
#include "libavutil/mathematics.h"
#include "libavutil/mem.h"
#include "sdipair.h"

/* The sample rate of SDI's embedded audio. */
#define SAMPLE_RATE 48000

/* A gap or an overlap in the audio up to this many samples is jitter in the
 * timestamps: the samples follow on all the same. */
#define MAX_JITTER 96

/* The most audio the pairing holds, 5 s; a gap or an overlap larger than that starts
 * the audio afresh. */
#define MAX_SAMPLES (5 * SAMPLE_RATE)

/* The silence written into a gap at a time. */
#define SILENCE_SAMPLES 1024

/* The most data packets the pairing holds; with more, the oldest is dropped. */
#define MAX_DATA 4096

struct SdiPair {
    AVRational frame_rate;
    int sample_size;             ///< bytes per sample, every channel; 0 without audio

    AVPacket *images[SDI_PAIR_MAX_IMAGES + 1]; ///< the images waiting, oldest first
    int64_t image_frames[SDI_PAIR_MAX_IMAGES + 1]; ///< the frame number of each
    SdiPairStats stats;
    int nb_images;

    int64_t next_frame;          ///< number of the next frame to take; INT64_MIN before any
    int64_t next_sample;         ///< number of that frame's first sample

    AVFifo *audio;               ///< the samples not taken yet
    int64_t audio_start;         ///< number of the first sample in audio; INT64_MIN before any
    uint8_t *silence;            ///< SILENCE_SAMPLES samples of silence

    int has_data;                ///< whether a data stream goes with the frames
    int data_images;             ///< a frame stops waiting for its data when the
                                 ///< pairing holds this many images
    int64_t newest_image;        ///< frame number of the image added last; INT64_MIN
                                 ///< before any
    AVPacket **data;             ///< its packets not taken yet, in the order they came
    int64_t *data_frames;        ///< the frame number of each
    int nb_data;
    int64_t last_data_frame;     ///< the frame of the data packet added last; INT64_MIN
    int64_t taken_frame;         ///< the frame taken last; INT64_MIN before any
    int data_late;               ///< data packets dropped as late since the last count
};

/* The number of the first sample of frame number frame, at the nominal rate. */
static int64_t frame_first_sample(const SdiPair *pair, int64_t frame)
{
    return av_rescale_rnd(frame, (int64_t)SAMPLE_RATE * pair->frame_rate.den,
                          pair->frame_rate.num, AV_ROUND_NEAR_INF);
}

/* The number of the sample after the last one in the FIFO. */
static int64_t audio_end(const SdiPair *pair)
{
    return pair->audio_start + (int64_t)av_fifo_can_read(pair->audio);
}

/* Drop the oldest n samples of the FIFO. */
static void drop_samples(SdiPair *pair, int64_t n)
{
    n = FFMIN(n, (int64_t)av_fifo_can_read(pair->audio));
    if (n <= 0)
        return;
    av_fifo_drain2(pair->audio, n);
    pair->audio_start += n;
}

/* Append n samples of silence to the FIFO. */
static int write_silence(SdiPair *pair, int64_t n)
{
    while (n > 0) {
        int chunk = (int)FFMIN(n, SILENCE_SAMPLES);
        int ret = av_fifo_write(pair->audio, pair->silence, chunk);
        if (ret < 0)
            return ret;
        n -= chunk;
    }
    return 0;
}

const SdiPairStats *ff_sdi_pair_stats(const SdiPair *pair)
{
    return &pair->stats;
}

int64_t ff_sdi_pair_oldest_frame(const SdiPair *pair)
{
    return pair->nb_images > 0 ? pair->image_frames[0] : INT64_MIN;
}

int64_t ff_sdi_pair_newest_frame(const SdiPair *pair)
{
    return pair->newest_image;
}

int ff_sdi_pair_is_full(const SdiPair *pair)
{
    return pair->nb_images >= SDI_PAIR_MAX_IMAGES;
}

SdiPair *ff_sdi_pair_alloc(AVRational frame_rate, int sample_size)
{
    SdiPair *pair = av_mallocz(sizeof(*pair));

    if (!pair)
        return NULL;
    pair->frame_rate = frame_rate;
    pair->sample_size = sample_size;
    pair->next_frame = INT64_MIN;
    pair->audio_start = INT64_MIN;
    pair->last_data_frame = INT64_MIN;
    pair->taken_frame = INT64_MIN;
    pair->newest_image = INT64_MIN;
    if (sample_size > 0) {
        pair->audio = av_fifo_alloc2(SAMPLE_RATE / 5, sample_size, AV_FIFO_FLAG_AUTO_GROW);
        pair->silence = av_mallocz((size_t)SILENCE_SAMPLES * sample_size);
        if (!pair->audio || !pair->silence) {
            ff_sdi_pair_free(&pair);
            return NULL;
        }
        // Room for the most audio held and a packet more
        av_fifo_auto_grow_limit(pair->audio, MAX_SAMPLES + 2 * SAMPLE_RATE);
    }
    return pair;
}

void ff_sdi_pair_free(SdiPair **pair)
{
    if (!*pair)
        return;
    for (int i = 0; i < (*pair)->nb_images; i++)
        av_packet_free(&(*pair)->images[i]);
    for (int i = 0; i < (*pair)->nb_data; i++)
        av_packet_free(&(*pair)->data[i]);
    av_freep(&(*pair)->data);
    av_freep(&(*pair)->data_frames);
    av_fifo_freep2(&(*pair)->audio);
    av_freep(&(*pair)->silence);
    av_freep(pair);
}

/*
 * The frame number of an image without a timestamp is the one after the image before.
 */
int ff_sdi_pair_add_video(SdiPair *pair, const AVPacket *pkt, AVRational time_base)
{
    int64_t frame;
    int ret;

    if (pkt->pts != AV_NOPTS_VALUE)
        frame = av_rescale_q_rnd(pkt->pts, time_base, av_inv_q(pair->frame_rate),
                                 AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
    else if (pair->nb_images > 0)
        frame = pair->image_frames[pair->nb_images - 1] + 1;
    else if (pair->next_frame != INT64_MIN)
        frame = pair->next_frame;
    else
        frame = 0;

    if (pair->next_frame != INT64_MIN && frame < pair->next_frame)
        return 0;
    if (pair->nb_images > 0 && frame <= pair->image_frames[pair->nb_images - 1])
        return 0;
    if (pair->nb_images > SDI_PAIR_MAX_IMAGES)
        return AVERROR(EAGAIN);

    pair->images[pair->nb_images] = av_packet_alloc();
    if (!pair->images[pair->nb_images])
        return AVERROR(ENOMEM);
    ret = av_packet_ref(pair->images[pair->nb_images], pkt);
    if (ret < 0) {
        av_packet_free(&pair->images[pair->nb_images]);
        return ret;
    }
    pair->image_frames[pair->nb_images++] = frame;
    pair->newest_image = frame;

    if (pair->next_frame == INT64_MIN) {
        pair->next_frame = frame;
        pair->next_sample = frame_first_sample(pair, frame);
    }
    return 0;
}

/*
 * Samples without a timestamp follow on from those before.
 */
int ff_sdi_pair_add_audio(SdiPair *pair, const AVPacket *pkt, AVRational time_base)
{
    const uint8_t *data = pkt->data;
    int64_t n, first, gap;
    int ret;

    if (pair->sample_size == 0)
        return 0;
    n = pkt->size / pair->sample_size;
    if (n == 0)
        return 0;

    if (pkt->pts != AV_NOPTS_VALUE)
        first = av_rescale_q_rnd(pkt->pts, time_base, (AVRational){ 1, SAMPLE_RATE },
                                 AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
    else if (pair->audio_start != INT64_MIN)
        first = audio_end(pair);
    else
        first = pair->next_sample != INT64_MIN && pair->next_frame != INT64_MIN
                    ? pair->next_sample : 0;

    if (pair->audio_start == INT64_MIN) {
        pair->audio_start = first;
    } else {
        gap = first - audio_end(pair);
        if (gap > MAX_SAMPLES || -gap > MAX_SAMPLES) {
            // A jump: the audio starts afresh
            drop_samples(pair, av_fifo_can_read(pair->audio));
            pair->audio_start = first;
        } else if (gap > MAX_JITTER) {
            ret = write_silence(pair, gap);
            if (ret < 0)
                return ret;
        } else if (gap < -MAX_JITTER) {
            int64_t skip = FFMIN(-gap, n);
            data += skip * pair->sample_size;
            n -= skip;
        }
    }

    ret = av_fifo_write(pair->audio, data, n);
    if (ret < 0)
        return ret;

    // Audio far ahead of the images loses its oldest samples
    drop_samples(pair, (int64_t)av_fifo_can_read(pair->audio) - MAX_SAMPLES);
    return 0;
}

int ff_sdi_pair_expect_data(SdiPair *pair, int max_images)
{
    if (max_images < 1 || max_images > SDI_PAIR_MAX_IMAGES)
        return AVERROR(EINVAL);
    pair->data_images = max_images;
    pair->data = av_calloc(MAX_DATA, sizeof(*pair->data));
    pair->data_frames = av_calloc(MAX_DATA, sizeof(*pair->data_frames));
    if (!pair->data || !pair->data_frames)
        return AVERROR(ENOMEM);
    pair->has_data = 1;
    return 0;
}

/* Drop data packet i. */
static void drop_data(SdiPair *pair, int i)
{
    av_packet_free(&pair->data[i]);
    pair->nb_data--;
    memmove(pair->data + i, pair->data + i + 1, (pair->nb_data - i) * sizeof(*pair->data));
    memmove(pair->data_frames + i, pair->data_frames + i + 1,
            (pair->nb_data - i) * sizeof(*pair->data_frames));
}

/*
 * A data packet without a timestamp goes with the frame after the one taken last.
 */
int ff_sdi_pair_add_data(SdiPair *pair, const AVPacket *pkt, AVRational time_base)
{
    int64_t frame;
    int ret;

    if (!pair->has_data)
        return 0;
    if (pkt->pts != AV_NOPTS_VALUE) {
        frame = av_rescale_q_rnd(pkt->pts, time_base, av_inv_q(pair->frame_rate),
                                 AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
    } else {
        frame = pair->taken_frame == INT64_MIN ? 0 : pair->taken_frame + 1;
    }
    if (pair->taken_frame != INT64_MIN && frame <= pair->taken_frame) {
        pair->data_late++;
        pair->stats.late_data++;
        return 0;
    }
    if (pair->nb_data == MAX_DATA) {
        drop_data(pair, 0);
        pair->data_late++;
        pair->stats.late_data++;
    }

    pair->data[pair->nb_data] = av_packet_alloc();
    if (!pair->data[pair->nb_data])
        return AVERROR(ENOMEM);
    ret = av_packet_ref(pair->data[pair->nb_data], pkt);
    if (ret < 0) {
        av_packet_free(&pair->data[pair->nb_data]);
        return ret;
    }
    pair->data_frames[pair->nb_data++] = frame;
    pair->last_data_frame = frame;
    return 0;
}

int ff_sdi_pair_take_data(SdiPair *pair, AVPacket *pkt)
{
    for (int i = 0; i < pair->nb_data; i++) {
        if (pair->data_frames[i] < pair->taken_frame) {
            // A frame that went without it, such as one that was dropped
            drop_data(pair, i--);
            pair->data_late++;
            pair->stats.late_data++;
        } else if (pair->data_frames[i] == pair->taken_frame) {
            av_packet_move_ref(pkt, pair->data[i]);
            drop_data(pair, i);
            return 1;
        }
    }
    return 0;
}

int ff_sdi_pair_data_late(SdiPair *pair)
{
    int late = pair->data_late;

    pair->data_late = 0;
    return late;
}

/* The number of the first sample of the next frame to take, which is the first image's:
 * an image after a gap starts at its own nominal sample. */
static int64_t first_image_sample(const SdiPair *pair)
{
    if (pair->image_frames[0] == pair->next_frame)
        return pair->next_sample;
    return frame_first_sample(pair, pair->image_frames[0]);
}

int ff_sdi_pair_ready(const SdiPair *pair, int nb_samples, int flush)
{
    if (pair->nb_images == 0)
        return 0;
    if (flush == SDI_PAIR_FLUSH || pair->nb_images >= SDI_PAIR_MAX_IMAGES)
        return 1;
    // Wait for the frame's data. The data stream is not interleaved with the video, so
    // the data can arrive after the images of later frames. The wait ends when data of
    // a later frame has arrived, or when the pairing holds enough images.
    if (pair->has_data && flush != SDI_PAIR_DATA_DUE &&
        pair->nb_images < pair->data_images &&
        (pair->last_data_frame == INT64_MIN ||
         pair->last_data_frame <= pair->image_frames[0]))
        return 0;
    if (pair->sample_size == 0 || pair->nb_images >= SDI_PAIR_AUDIO_IMAGES)
        return 1;
    if (pair->audio_start == INT64_MIN)
        return 0;
    return audio_end(pair) >= first_image_sample(pair) + nb_samples;
}

int ff_sdi_pair_take(SdiPair *pair, AVPacket *video, uint8_t *samples, int nb_samples)
{
    int64_t first;

    if (pair->nb_images == 0)
        return AVERROR(EAGAIN);

    first = first_image_sample(pair);
    pair->next_frame = pair->image_frames[0];
    pair->taken_frame = pair->image_frames[0];
    av_packet_move_ref(video, pair->images[0]);
    av_packet_free(&pair->images[0]);
    pair->nb_images--;
    memmove(pair->images, pair->images + 1, pair->nb_images * sizeof(*pair->images));
    memmove(pair->image_frames, pair->image_frames + 1,
            pair->nb_images * sizeof(*pair->image_frames));
    pair->stats.frames++;

    if (pair->sample_size > 0) {
        int64_t lead = 0, n = 0;

        if (pair->audio_start != INT64_MIN) {
            drop_samples(pair, first - pair->audio_start);
            // Audio that starts later than the frame leaves silence before it
            lead = FFMIN(FFMAX(pair->audio_start - first, 0), nb_samples);
            n = FFMIN((int64_t)av_fifo_can_read(pair->audio), nb_samples - lead);
        } else {
            lead = nb_samples;
        }
        memset(samples, 0, (size_t)lead * pair->sample_size);
        if (n > 0) {
            av_fifo_read(pair->audio, samples + lead * pair->sample_size, n);
            pair->audio_start += n;
        }
        memset(samples + (lead + n) * pair->sample_size, 0,
               (size_t)(nb_samples - lead - n) * pair->sample_size);
        if (n < nb_samples)
            pair->stats.silent_frames++;
    }

    pair->next_frame++;
    pair->next_sample = first + nb_samples;
    return 0;
}

int ff_sdi_pair_drop(SdiPair *pair, AVPacket *video, uint8_t *samples, int nb_samples)
{
    SdiPairStats stats = pair->stats;
    int ret = ff_sdi_pair_take(pair, video, samples, nb_samples);

    // A frame that is dropped is not a frame taken, and its silence is not counted
    pair->stats = stats;
    return ret;
}
