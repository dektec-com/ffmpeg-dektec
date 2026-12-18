/*
 * SDI frames taken apart and put together with CDTAPI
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

#ifndef AVFORMAT_SDIFRAME_H
#define AVFORMAT_SDIFRAME_H

#include <stdint.h>

#include "libavcodec/packet.h"
#include "avformat.h"
#include "sdicommon.h"

#include "cdtapi_sdi.h"

/*
 * The SDI frames of the sdi muxer and demuxer and of the dektec device: an unpacker
 * takes a frame apart with CDTAPI's parser into an image and audio, a packer puts one
 * together with CDTAPI's builder from the packets of a video and an audio stream. Each
 * works on a frame a DtSdiView describes: one in a buffer of its user's, or one a
 * channel lends where the card wrote it or will send it.
 *
 * Shared by libavformat and libavdevice, which each compile it.
 */

/**
 * The threads option of the sdi format and the dektec device: FF_SDI_THREADS_AUTO for
 * FF_SDI_AUTO_THREADS threads, each frame divided as its standard calls for; 1 for none
 * but the caller's; or more.
 */
#define FF_SDI_THREADS_AUTO 0
#define FF_SDI_AUTO_THREADS 4

/**
 * The channels of audio a frame carries: four groups of four.
 */
#define FF_SDI_AUDIO_MAX_CHANNELS 16

/* ---- Taking frames apart ---- */

typedef struct SdiUnpacker SdiUnpacker;

/**
 * Allocate an unpacker for frames of the standard info, with the threads of the threads
 * option. Its images are wrapped yuv422p10le frames, or v210 packets with v210 set.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_unpacker_alloc(SdiUnpacker **unpacker, void *log_ctx,
                          const struct SdiInfo *info, int threads, int v210);

/**
 * Free an unpacker, and set *unpacker to NULL.
 */
void ff_sdi_unpacker_free(SdiUnpacker **unpacker);

/**
 * The view the caller points at each frame before ff_sdi_unpacker_parse().
 */
DtSdiView *ff_sdi_unpacker_view(SdiUnpacker *unpacker);

/**
 * Add the video stream to s, as stream 0: wrapped frames or v210 packets of the
 * standard's image, which count in frames, nb_frames of them, 0 when not known.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_unpacker_add_video_stream(SdiUnpacker *unpacker, AVFormatContext *s,
                                     int64_t nb_frames);

/**
 * Set the video stream's colour properties and sample aspect ratio from the signalling
 * of vpid, the payload ID an input detected, with byte 1 in the least significant bits
 * as DtDetVidStd has it. Without it, the first frame with a payload ID sets them. A
 * vpid CDTAPI does not know sets nothing.
 *
 * @return 0
 */
int ff_sdi_unpacker_set_vpid(SdiUnpacker *unpacker, uint32_t vpid);

/**
 * Add the audio stream to s: nb_channels of 24-bit PCM at 48 kHz, which count in
 * samples. A frame with fewer channels gives silence on the others, one with more loses
 * those beyond.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_unpacker_add_audio_stream(SdiUnpacker *unpacker, AVFormatContext *s,
                                     int nb_channels);

/**
 * Add an ST 2038 stream to s: the ancillary packets of each frame, but its audio and
 * payload ID, one packet of the stream per line that has any, with the timestamp of the
 * frame's image, as SMPTE ST 2038 carries them in MPEG-TS. The packets of every link go
 * into the one stream. Call it before the first frame.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_unpacker_add_anc_stream(SdiUnpacker *unpacker, AVFormatContext *s);

/**
 * Take apart the frame the view describes: its image goes into pkt, with frame_number
 * as its timestamp, and its audio waits for ff_sdi_unpacker_audio(). The view may point
 * elsewhere once this returns. A wrapped frame takes its colour properties and sample
 * aspect ratio from the frame's payload ID; a frame without one has them unspecified.
 *
 * In 3G level B the view describes one picture, field 1 or field 2 of a frame of the
 * interface, and frame_number counts pictures. The picture's timestamp is its place:
 * even for field 1 and odd for field 2, as DtSdiView_GetLevelBField() gives the field.
 * A picture whose field does not fit, the first after a start in field 2 or one after
 * a picture that was lost, moves the places on by one, and a loss is logged.
 *
 * The audio's timestamp is the number of its first sample: from the frame's place in
 * the audio cadence of a 1001 rate, which the frame carries, so that the timestamps
 * follow the samples from whichever place the frames start; or else from frame_number,
 * in 3G level B from the picture's place, field 1 starting a frame of the interface and
 * field 2 ending it.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_unpacker_parse(SdiUnpacker *unpacker, int64_t frame_number, AVPacket *pkt);

/**
 * The channels the frame parsed last carried: up to the last one with valid audio. A
 * channel whose samples are all marked not valid is one a transmitter fills for the
 * channels of a group that have no audio, so it does not count unless a valid one
 * follows it.
 */
int ff_sdi_unpacker_nb_channels(const SdiUnpacker *unpacker);

/**
 * Put the audio of the frame parsed last into pkt, once, for the audio stream.
 *
 * @return 1 with a packet, 0 without: there is no audio stream, or the frame's audio
 *         went out already; or a negative error code
 */
int ff_sdi_unpacker_audio(SdiUnpacker *unpacker, AVPacket *pkt);

/**
 * Put the next line of ancillary packets of the frame parsed last into pkt, for the
 * ST 2038 stream. A packet whose checksum was wrong goes with a right one, which is
 * logged once.
 * @return 1 with a packet, 0 without: there is no ST 2038 stream, or the frame's lines
 *         went out already; or a negative error code
 */
int ff_sdi_unpacker_anc(SdiUnpacker *unpacker, AVPacket *pkt);

/* ---- Putting frames together ---- */

typedef struct SdiPacker SdiPacker;

/**
 * Allocate a packer for frames of the standard info, from the images of video_stream,
 * and the audio of audio_stream, or none without one, in nb_channels channels, or the
 * stream's with -1. Builds the line CRCs and packet checksums when checksums is set.
 *
 * The images are v210 packets, or wrapped frames. The builder takes v210 and frames in
 * yuv422p10le, y210le, yuv422p and uyvy422 as they are, at the standard's size; frames
 * of another format or size are scaled and converted to yuv422p10le.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_packer_alloc(SdiPacker **packer, void *log_ctx, const struct SdiInfo *info,
                        int threads, int checksums, AVStream *video_stream,
                        AVStream *audio_stream, int nb_channels);

/**
 * Free a packer, and set *packer to NULL.
 */
void ff_sdi_packer_free(SdiPacker **packer);

/**
 * The view the caller points at room for each frame before ff_sdi_packer_build().
 */
DtSdiView *ff_sdi_packer_view(SdiPacker *packer);

/**
 * The size of a frame of the standard, without padding. In 3G level B it is a frame of
 * the interface, with two pictures, which the packer builds one at a time.
 */
size_t ff_sdi_packer_frame_size(const SdiPacker *packer);

/**
 * Give each frame its place in the audio cadence of a 1001 rate or of 3G level B from
 * place 1 on, the places of field 1 and field 2 in turn in level B, rather than the
 * builder's own cadence, which starts with field 2 as an output channel sends it. For a
 * file, whose frames start at place 1 and with field 1. Call it before the first frame.
 */
void ff_sdi_packer_count_places(SdiPacker *packer);

/**
 * Put the ancillary packets of the smpte_2038 stream of s into the frames, if s has
 * such a stream. Call this before the first packet. More than one such stream is an
 * error.
 *
 * A frame gets the packets that have its image's timestamp. It waits for them as
 * ff_sdi_pair_expect_data() describes, which also explains max_images.
 * Packets that arrive after their frame was built are left out, and their count is
 * logged.
 *
 * Where a packet goes:
 *  - in the HANC when its horizontal offset lies past the active part, else in the
 *    VANC;
 *  - in the luma or the chroma stream, as its flag says;
 *  - in the order of the lines and offsets;
 *  - in 3G level B, on the link of its line;
 *  - in 2160p, a VANC packet on the first link with room, a HANC packet on the first
 *    link.
 *
 * These packets are left out, and each kind is logged once:
 *  - the payload ID, which the packer writes from the video's colour properties;
 *  - audio, which comes from the audio stream;
 *  - a VANC packet on a line that has no VANC;
 *  - a VANC packet that fits in no link;
 *  - packets that the builder refuses; the frame then goes without them.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_packer_find_anc_stream(SdiPacker *packer, AVFormatContext *s, int max_images);

/**
 * Hand the packer a packet of the video, the audio or the ST 2038 stream; one of
 * another stream is left out.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_packer_add(SdiPacker *packer, const AVPacket *pkt);

/**
 * Return the frame number of the oldest image that the packer holds, or INT64_MIN when
 * it holds none.
 */
int64_t ff_sdi_packer_oldest_frame(const SdiPacker *packer);

/**
 * Return the frame number of the image added last, or INT64_MIN before any.
 */
int64_t ff_sdi_packer_newest_frame(const SdiPacker *packer);

/**
 * Return what the packer's pairing has counted.
 */
const struct SdiPairStats *ff_sdi_packer_stats(const SdiPacker *packer);

/**
 * Tell whether the packer holds as many images as it can. The next frame is then ready
 * in any case, and a caller that must lose no image adds none until one is taken.
 */
int ff_sdi_packer_is_full(const SdiPacker *packer);

/**
 * Make the packer keep the image of the frame it built last, for
 * ff_sdi_packer_build_again(). It keeps a reference, not a copy.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_packer_keep_last(SdiPacker *packer);

/**
 * Tell whether the next frame can be built; see ff_sdi_pair_ready() for flush.
 *
 * @return 1 or 0, or a negative error code
 */
int ff_sdi_packer_ready(SdiPacker *packer, int flush);

/**
 * Build the next frame, which ff_sdi_packer_ready() said is ready, into the room the
 * view describes. A frame the builder refuses is built black and silent, so that room a
 * channel lent still holds a frame.
 *
 * The payload ID carries the image's colour: its transfer characteristic, primaries,
 * colour space, range and display aspect ratio, each from the frame where it is
 * specified, else from the video stream, else the standard's default. A value the
 * standard cannot carry gives way to its default, which is logged once.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_packer_build(SdiPacker *packer);

/**
 * The two steps of ff_sdi_packer_build(), for a caller with two threads. One thread adds
 * packets, and the other takes and builds the frames.
 *
 * ff_sdi_packer_take() takes the next frame's image, audio and data out of the pairing.
 * It needs the room of the view, to place the data. The caller keeps the thread that
 * adds packets out while it runs. ff_sdi_packer_build_taken() then builds the frame into
 * the room of the view. It touches nothing that the adding thread uses, so that thread
 * can add packets meanwhile.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_packer_take(SdiPacker *packer);
int ff_sdi_packer_build_taken(SdiPacker *packer);

/**
 * Build the frame that was built last again, into the room the view describes: its
 * image, with silence and without its ancillary packets. Without such a frame, or when
 * the packer does not keep it, the frame is black; see ff_sdi_packer_keep_last(). The
 * frame takes its place in the cadence.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_packer_build_again(SdiPacker *packer);

/**
 * Drop the next frame, which ff_sdi_packer_ready() said is ready: its image, its audio
 * and its data are taken and left out. The cadence of the frames that are built does not
 * move.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_packer_drop(SdiPacker *packer);

/**
 * Build a black and silent frame into the room the view describes, such as field 2 of a
 * last frame of 3G level B whose picture never came. It takes its place in the cadence.
 *
 * @return 0, or a negative error code
 */
int ff_sdi_packer_build_black(SdiPacker *packer);

#endif /* AVFORMAT_SDIFRAME_H */
