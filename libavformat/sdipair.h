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

#ifndef AVFORMAT_SDIPAIR_H
#define AVFORMAT_SDIPAIR_H

#include <stdint.h>

#include "libavcodec/packet.h"
#include "libavutil/rational.h"

/**
 * Pairs the packets of a video stream and of an audio stream into SDI frames: each
 * frame's image, and the audio samples the frame carries.
 *
 * It counts in frames and in samples at 48 kHz, from the packets' timestamps rounded to
 * the nearest frame or sample, so that timestamps a little off put each packet where it
 * belongs: microseconds at a rate whose frame does not last a whole number of them, for
 * example. A frame's samples follow on from those of the frame before. Audio that leaves
 * a gap of more than a few samples gets silence in the gap; audio that overlaps loses the
 * samples already passed. A frame whose audio does not come in time is paired with
 * silence where the audio is missing.
 *
 * Shared by the sdi muxer and the dektec output device, which each compile it.
 */
typedef struct SdiPair SdiPair;

/**
 * The largest number of images the pairing holds. When it holds this many,
 * ff_sdi_pair_ready() says that the oldest frame is ready, even if its audio or data
 * is not complete.
 */
#define SDI_PAIR_MAX_IMAGES 16

/**
 * How long a frame waits for its audio, counted in images that the pairing holds. The
 * frame's own image counts too. When the pairing holds this many, the frame is ready,
 * and silence replaces the audio that is missing.
 */
#define SDI_PAIR_AUDIO_IMAGES 8

/**
 * Allocate a pairing for frames at frame_rate, with audio samples of sample_size bytes,
 * every channel included, or 0 for frames without audio.
 *
 * @return the pairing, or NULL when out of memory
 */
SdiPair *ff_sdi_pair_alloc(AVRational frame_rate, int sample_size);

/**
 * Free a pairing and the packets it holds, and set *pair to NULL.
 */
void ff_sdi_pair_free(SdiPair **pair);

/**
 * Add the image in pkt, whose timestamps count in time_base. The pairing takes a
 * reference. An image for a frame already taken, or for a frame that has one already,
 * is left out.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_pair_add_video(SdiPair *pair, const AVPacket *pkt, AVRational time_base);

/**
 * Add the audio samples in pkt, whose timestamps count in time_base. They are copied.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_pair_add_audio(SdiPair *pair, const AVPacket *pkt, AVRational time_base);

/**
 * Tell the pairing that the frames also have a data stream. Call this before adding
 * any packet.
 *
 * A data packet belongs to the frame of its timestamp. The data stream is not
 * interleaved with the video, so a frame's data packets can arrive after the images of
 * later frames. A frame therefore waits for its data. The wait ends when:
 *  - a data packet of a later frame arrives, which shows that this frame's data is
 *    complete; or
 *  - the pairing holds max_images images, counting the frame's own.
 *
 * max_images is between 1 and SDI_PAIR_MAX_IMAGES.
 *
 * A packet that arrives after ff_sdi_pair_take() has taken its frame is left out.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_pair_expect_data(SdiPair *pair, int max_images);

/**
 * Add a packet of the data stream, whose timestamps count in time_base. The pairing
 * takes a reference. A packet for a frame already taken is left out, and counted.
 * @return 0, or a negative error code
 */
int ff_sdi_pair_add_data(SdiPair *pair, const AVPacket *pkt, AVRational time_base);

/**
 * Move the next data packet of the frame taken last into pkt, in the order they came.
 * Packets of frames before it are dropped, and counted.
 * @return 1 with a packet, 0 when that frame has no more
 */
int ff_sdi_pair_take_data(SdiPair *pair, AVPacket *pkt);

/**
 * The data packets left out or dropped since the last call.
 */
int ff_sdi_pair_data_late(SdiPair *pair);

/**
 * The values of the flush argument of ff_sdi_pair_ready(). They say what a frame waits
 * for.
 */
enum {
    SDI_PAIR_WAIT     = 0, ///< wait for the frame's audio and its data
    SDI_PAIR_FLUSH    = 1, ///< wait for nothing; used at the end of the stream
    SDI_PAIR_DATA_DUE = 2, ///< wait for the audio only; used when the caller needs
                           ///< the frame now, even if its data is not complete
};

/**
 * Tell whether the next frame can be taken with nb_samples samples.
 *
 * The frame is ready when its image has arrived and nothing is left to wait for:
 *  - It waits for its audio until the pairing holds SDI_PAIR_AUDIO_IMAGES images.
 *  - With a data stream, it waits for its data as ff_sdi_pair_expect_data() describes.
 *  - When the pairing holds SDI_PAIR_MAX_IMAGES images, it is ready in any case.
 *
 * flush is SDI_PAIR_WAIT, SDI_PAIR_FLUSH or SDI_PAIR_DATA_DUE. The enum above says
 * which of these waits each value skips.
 *
 * @return 1 when the frame is ready, 0 when it is not
 */
int ff_sdi_pair_ready(const SdiPair *pair, int nb_samples, int flush);

/**
 * What the pairing has counted since it was allocated.
 */
typedef struct SdiPairStats {
    int64_t frames;          ///< frames taken
    int64_t silent_frames;   ///< frames taken with silence for audio that was missing
    int64_t late_data;       ///< data packets left out or dropped as late
} SdiPairStats;

/**
 * Return the pairing's counts.
 */
const SdiPairStats *ff_sdi_pair_stats(const SdiPair *pair);

/**
 * Return the frame number of the oldest image that the pairing holds, or INT64_MIN
 * when it holds none.
 */
int64_t ff_sdi_pair_oldest_frame(const SdiPair *pair);

/**
 * Return the frame number of the image added last, or INT64_MIN before any.
 */
int64_t ff_sdi_pair_newest_frame(const SdiPair *pair);

/**
 * Tell whether the pairing holds SDI_PAIR_MAX_IMAGES images. The next frame is then
 * ready in any case, and a caller that must lose no image adds none until one is taken.
 */
int ff_sdi_pair_is_full(const SdiPair *pair);

/**
 * Take the next frame: move its image into video, and copy its nb_samples samples into
 * samples, silence where the audio has none. Call it only when ff_sdi_pair_ready()
 * says the frame is ready.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_pair_take(SdiPair *pair, AVPacket *video, uint8_t *samples, int nb_samples);

/**
 * Take the next frame as ff_sdi_pair_take() does, for a caller that leaves the frame
 * out. The frame is not counted as taken, and silence in it is not counted.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_pair_drop(SdiPair *pair, AVPacket *video, uint8_t *samples, int nb_samples);

#endif /* AVFORMAT_SDIPAIR_H */
