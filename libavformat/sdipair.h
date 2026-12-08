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
 * The most images the pairing holds, and so the most a frame waits behind for its data;
 * with more, it goes without what has not come.
 */
#define SDI_PAIR_MAX_IMAGES 16

/**
 * The images a frame waits behind for its audio, its own among them; with as many, it
 * goes with silence where the audio is missing.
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
 * Pair the packets of a data stream too: each goes with the frame of its timestamp, and
 * a frame waits for its data until data of a later frame comes, or until the pairing
 * holds max_images images, its own among them, from 1 to SDI_PAIR_MAX_IMAGES; see
 * ff_sdi_pair_ready().
 *
 * With adapt, a frame waits behind fewer images when the data has come sooner: the
 * pairing notes with each data packet how many images of later frames had come before
 * it, and a frame waits for one image more than the most that it noted in the last half
 * minute to a minute, or in the last 16 to 32 frames with data when those took longer,
 * max_images at most. So data that comes before its image, as from
 * an input that gives both at once, is not waited for, and a frame without data in a
 * stream that has little is not held up; a packet that comes later than any before it
 * is left out, and the frames after it wait longer. Until packets of 16 frames have
 * come, the pairing has too little to go by, and a frame waits behind max_images.
 * Without adapt it always does, as for a file, which nothing hurries.
 *
 * Call it before adding any packet.
 * @return 0, or a negative error code
 */
int ff_sdi_pair_expect_data(SdiPair *pair, int max_images, int adapt);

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
 * What ff_sdi_pair_ready() waits for, given as its flush.
 */
enum {
    SDI_PAIR_WAIT     = 0, ///< the frame's audio and its data
    SDI_PAIR_FLUSH    = 1, ///< nothing: any image there is ready, as at the end
    SDI_PAIR_DATA_DUE = 2, ///< its audio only, as for a caller that needs the frame
                           ///< before its data has all come
};

/**
 * Tell whether the next frame can be taken with nb_samples samples: its image is there,
 * and so are its audio and, with a data stream, its data, or what has not come is too
 * late to wait for. A data stream is not interleaved with the video, so a frame's data
 * may come after the images of later frames: it is all there once data of a later
 * frame has come, and until then the frame waits, as long as the pairing holds fewer
 * images than ff_sdi_pair_expect_data() says. For its audio it waits as long as the
 * pairing holds fewer than SDI_PAIR_AUDIO_IMAGES. flush says what not to wait for:
 * SDI_PAIR_WAIT, SDI_PAIR_FLUSH or SDI_PAIR_DATA_DUE.
 */
int ff_sdi_pair_ready(const SdiPair *pair, int nb_samples, int flush);

/**
 * Take the next frame: move its image into video, and copy its nb_samples samples into
 * samples, silence where the audio has none. Call it only when ff_sdi_pair_ready()
 * says the frame is ready.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_pair_take(SdiPair *pair, AVPacket *video, uint8_t *samples, int nb_samples);

#endif /* AVFORMAT_SDIPAIR_H */
