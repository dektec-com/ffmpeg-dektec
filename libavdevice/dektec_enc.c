/*
 * DekTec hardware output
 * Copyright (c) 2022-2024 DekTec, Jeroen Steendam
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

/**
 * @file dektec_enc.c
 * DekTec hardware output
 * @author Jeroen Steendam
 */

#include "avdevice.h"
#include "dektec_common.h"
#include "dektec_sched.h"
#include "libavcodec/codec_desc.h"
#include "libavformat/avformat.h"
#include "libavformat/sdicommon.h"
#include "libavformat/sdiframe.h"
#include "libavformat/sdipair.h"
#include "libavformat/mux.h"
#include "libavutil/internal.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "libavutil/thread.h"
#include "libavutil/time.h"
#include "libavutil/imgutils.h"
#include "libavutil/x86/cpu.h"
#include "libswscale/swscale.h"
#include "libswscale/swscale_internal.h"

#include "cdtapi.h"
#include "cdtapi_avfifo.h"

#include "config.h"

#if CONFIG_LIBCDTAPI_NMOS
#include "dektec_nmos.h"
#endif
#if HAVE_INTRINSICS_SSE2
#include <emmintrin.h> // SSE2 intrinsics
#include <immintrin.h> // Other intrinsics
#if defined(__GNUC__)
#pragma GCC target("ssse3")
#endif
#endif

#include <time.h>

#define MAX_AUDIO_STREAMS 8
#define MAX_VIDEO_STREAMS 1
#define MAX_STREAMS MAX_AUDIO_STREAMS + MAX_VIDEO_STREAMS

typedef struct DekTecMuxContext {
    const AVClass *av_class;

    int port;
    int64_t serial_number;
    DtDevice* device;
    DtOutpChannel* output;
    int raw_frame_size;             // Size in bytes of a frame as the FIFO stores it

    int delay_ms;                   // The delay option
    int reserve_ms;                 // The reserve option
    int realtime;                   // The realtime option
    int reserve;                    // The reserve in frames, rounded up
    int64_t delay_ns;               // The delay in ns
    AVRational frame_rate;          // The frame rate of the standard
    int64_t frame_ns;               // The frame period in ns
    int video_index;                // The index of the video stream

    // The sender: the thread that gives the card its frames. The lock guards the
    // packer's pairing and the fields up to is_sending.
    pthread_t sender;
    int has_sender;                 // The thread runs and has not been joined
    int has_lock;                   // The lock and the conditions exist
    pthread_mutex_t lock;
    pthread_cond_t wake_sender;     // A packet arrived, or no packet follows
    pthread_cond_t wake_writer;     // A frame left the pairing, or the sender stopped
    int no_more;                    // No packet follows: the stream ended
    int64_t writer_wait_us;         // The longest that a packet waited to be added
    int sender_done;                // The sender stopped
    int sender_error;               // Its error, or 0
    FFDektecRef ref;                // The reference point, which realtime uses

    // What only the sender uses
    int is_sending;                 // The card sends
    int is_first;                   // The next frame takes the place nearest to its due time:
                                    // none has gone out since the card started, or since the
                                    // source fell behind
    int64_t start_us;               // When the card started, from av_gettime_relative()
    int64_t last_frame_us;          // When the last frame went to the card; 0 before
    int warned_realtime;            // The hint at the realtime option was given
    int warned_reserve;             // The card cannot hold the reserve, and this was said
    int64_t frames_sent;            // The frames of the source handed to the card
    int64_t dropped_frames;         // Frames dropped because they were too old
    int64_t black_frames;           // Places filled with a black frame
    int64_t repeated_frames;        // Places filled with the last frame again
    int64_t total_underflows;       // Times the card ran out of frames while sending
    int64_t offset_count;           // Frames whose start was compared with their due time
    int64_t offset_min, offset_max; // The earliest and latest start against the due time
    int64_t offset_sum;             // The sum of these differences

    void (*copy)(const AVFrame *src, AvFifo_Frame *dst);
    void (*copy_interlaced)(const AVFrame *src, AvFifo_Frame *field0, AvFifo_Frame *field1);

    AvFifo_TxFifo **fifos;

    DtTimeOfDay start_tod;
    int64_t start_time[MAX_STREAMS];
    int64_t max_buffer_time;
    AVRational time_scale;

    char* option_standard;          ///< option sdi standard
    int aspp;                       // Audio samples per packet
    int pf;                         // Pixel format
    int pm;                         // Packing mode
    int ps;                         // RTP payload size
    int pt;                         // RTP payload type
    int sch;                        // Scheduling mode
    int threads;                    // The threads option: FF_DEKTEC_THREADS_AUTO, 1 or 2+
    char *url_v;                    // Video URL
    char *url_a[MAX_AUDIO_STREAMS]; // Audio URLS
    int is_interlaced;

    struct SwsContext *scale_context;
    AVFrame *scale_frame;
    int dst_format;

    SdiPacker *packer;              // Builds each SDI frame in room the card lends

    int (*write_header)(struct AVFormatContext *);
    int (*write_packet)(struct AVFormatContext *, AVPacket *pkt);
    int (*write_trailer)(struct AVFormatContext *);

#if CONFIG_LIBCDTAPI_NMOS
    char *nmos_registry;            // The NMOS registry, or "auto"; NULL or empty for none
    char *nmos_label;               // The NMOS node's label; NULL for the default
    char *nmos_host;                // The address the node's APIs are reached at
    int nmos_port;                  // The port of the node's APIs; 0 for any free one
    FFDektecNmos *nmos;             // The node, while the output is open
#endif
} DekTecMuxContext;

#define OFFSET(x) (int)offsetof(DekTecMuxContext, x)
#define AUDIO_ENC_FLAGS AV_OPT_FLAG_ENCODING_PARAM | AV_OPT_FLAG_AUDIO_PARAM
#define VIDEO_ENC_FLAGS AV_OPT_FLAG_ENCODING_PARAM | AV_OPT_FLAG_VIDEO_PARAM
#define ENC_FLAGS VIDEO_ENC_FLAGS | AUDIO_ENC_FLAGS
#define St2110_PackingMode_Line 2
static const AVOption options[] = {
    { "sdi_standard", "", OFFSET(option_standard), AV_OPT_TYPE_STRING, {.str = ""}, 0, 0, AV_OPT_FLAG_ENCODING_PARAM, NULL},
    { "delay", "how long after a frame arrives it goes onto the cable, in ms", OFFSET(delay_ms), AV_OPT_TYPE_INT, { .i64 = 240 }, 1, 1000, AV_OPT_FLAG_ENCODING_PARAM, NULL},
    { "realtime", "the source delivers at its own rate: a frame that is too old is dropped", OFFSET(realtime), AV_OPT_TYPE_BOOL, { .i64 = 1 }, 0, 1, AV_OPT_FLAG_ENCODING_PARAM, NULL},
    { "reserve", "how far ahead of the cable the card gets its frames, in ms", OFFSET(reserve_ms), AV_OPT_TYPE_INT, { .i64 = 120 }, 80, 200, AV_OPT_FLAG_ENCODING_PARAM, NULL},
    { "threads", "threads an SDI frame is coded over: auto, 1 for one, or more", OFFSET(threads), AV_OPT_TYPE_INT, { .i64 = FF_DEKTEC_THREADS_AUTO }, 0, INT_MAX, AV_OPT_FLAG_ENCODING_PARAM, "threads"},
    { "auto", "4 threads, and as many pieces as the standard calls for", 0, AV_OPT_TYPE_CONST, { .i64 = FF_DEKTEC_THREADS_AUTO }, 0, 0, AV_OPT_FLAG_ENCODING_PARAM, "threads"},

    { "aspp", "Number of audio samples per packet", OFFSET(aspp), AV_OPT_TYPE_INT, {.i64 = 48}, 1, INT_MAX, AUDIO_ENC_FLAGS, NULL},

    { "pf", "Pixel format", OFFSET(pf), AV_OPT_TYPE_INT, {.i64 = -1}, -1, 10, VIDEO_ENC_FLAGS, "pixel_format"},
    { "auto", NULL, 0, AV_OPT_TYPE_CONST, {.i64 = -1}, 0, 0, VIDEO_ENC_FLAGS, "pixel_format"},
    { "8", NULL, 0, AV_OPT_TYPE_CONST, {.i64 = 8}, 0, 0, VIDEO_ENC_FLAGS, "pixel_format"},
    { "10", NULL, 0, AV_OPT_TYPE_CONST, {.i64 = 10}, 0, 0, VIDEO_ENC_FLAGS, "pixel_format"},
    
    { "pm", "Packing mode", OFFSET(pm), AV_OPT_TYPE_INT, {.i64 = St2110_PackingMode_Block}, 0, 2, ENC_FLAGS, "packing_mode"},
    { "block", NULL, 0, AV_OPT_TYPE_CONST, {.i64 = St2110_PackingMode_Block}, 0, 0, ENC_FLAGS, "packing_mode"},
    { "line", NULL, 0, AV_OPT_TYPE_CONST, {.i64 = St2110_PackingMode_Line}, 0, 0, ENC_FLAGS, "packing_mode"},
    { "general", NULL, 0, AV_OPT_TYPE_CONST, {.i64 = St2110_PackingMode_General}, 0, 0, ENC_FLAGS, "packing_mode"},

    { "ps", "RTP payload size in bytes", OFFSET(ps), AV_OPT_TYPE_INT, {.i64 = -1}, -1, INT_MAX, ENC_FLAGS, NULL},

    { "pt",   "RTP payload type", OFFSET(pt),    AV_OPT_TYPE_INT, {.i64 = 96}, 96, 127, ENC_FLAGS, NULL},

    { "sch",   "Scheduling mode", OFFSET(sch),    AV_OPT_TYPE_INT, {.i64 = St2110_Scheduling_Gapped}, 0, 1, ENC_FLAGS, "scheduling_mode"},
    { "gapped", NULL, 0, AV_OPT_TYPE_CONST, {.i64 = St2110_Scheduling_Gapped}, 0, 0, ENC_FLAGS, "scheduling_mode"},
    { "linear", NULL, 0, AV_OPT_TYPE_CONST, {.i64 = St2110_Scheduling_Linear}, 0, 0, ENC_FLAGS, "scheduling_mode"},

    { "url:v",   "Destination IP or hostname and port", OFFSET(url_v),    AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, VIDEO_ENC_FLAGS, NULL},
    { "url:a",   "Destination IP or hostname and port", OFFSET(url_a[0]), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, AUDIO_ENC_FLAGS, NULL},
    { "url:a:0", "Destination IP or hostname and port", OFFSET(url_a[0]), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, AUDIO_ENC_FLAGS, NULL},
    { "url:a:1", "Destination IP or hostname and port", OFFSET(url_a[1]), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, AUDIO_ENC_FLAGS, NULL},
    { "url:a:2", "Destination IP or hostname and port", OFFSET(url_a[2]), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, AUDIO_ENC_FLAGS, NULL},
    { "url:a:3", "Destination IP or hostname and port", OFFSET(url_a[3]), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, AUDIO_ENC_FLAGS, NULL},
    { "url:a:4", "Destination IP or hostname and port", OFFSET(url_a[4]), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, AUDIO_ENC_FLAGS, NULL},
    { "url:a:5", "Destination IP or hostname and port", OFFSET(url_a[5]), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, AUDIO_ENC_FLAGS, NULL},
    { "url:a:6", "Destination IP or hostname and port", OFFSET(url_a[6]), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, AUDIO_ENC_FLAGS, NULL},
    { "url:a:7", "Destination IP or hostname and port", OFFSET(url_a[7]), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, AUDIO_ENC_FLAGS, NULL},
#if CONFIG_LIBCDTAPI_NMOS
    { "nmos_registry", "register the SMPTE 2110 streams with this NMOS registry, or auto to find one", OFFSET(nmos_registry), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, ENC_FLAGS, NULL},
    { "nmos_label", "the label of the NMOS node; ffmpeg-<serial>:<port> when not given", OFFSET(nmos_label), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, ENC_FLAGS, NULL},
    { "nmos_host", "the address at which controllers reach the NMOS node", OFFSET(nmos_host), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, ENC_FLAGS, NULL},
    { "nmos_port", "the port of the NMOS node's APIs, 0 for any free one", OFFSET(nmos_port), AV_OPT_TYPE_INT, {.i64 = 0}, 0, 65535, ENC_FLAGS, NULL},
#endif

    { NULL },
};

#define TIMED_LOG(avcl, level, fmt, ...)                                       \
    do {                                                                       \
        struct tm ts;                                                          \
        char buf[80];                                                          \
        ts = *localtime(&(time_t){time(NULL)});                                \
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &ts);                  \
        av_log(avcl, level, "[%s] " fmt, buf, ## __VA_ARGS__);                 \
    } while (0)

#define TIMED_LOG_US(avcl, level, fmt, ...)                                    \
    do {                                                                       \
        int64_t time = 0;                                                      \
        time = av_gettime();                                                   \
        av_log(avcl, level, "[%" PRId64 "] " fmt, time, ##__VA_ARGS__);        \
    } while (0)

// How long the output waits for room for a frame in the card's buffer, in ms.
#define LEND_TIMEOUT_MS 2000

// How long the sender sleeps when it has nothing to do, in microseconds.
#define SENDER_SLEEP_US 1000

// The window of the reference point, in ns: it is the smallest difference between
// arrival and timestamp of this long.
#define REF_WINDOW_NS (10 * (int64_t)1000000000)

// An empty place gets the last frame again while the last frame of the source is no
// older than this, in microseconds. After that it is black.
#define REPEAT_US 500000

// How long after its start a card may take to tell its frame grid, in microseconds.
// After that the sender estimates when a frame will start.
#define GRID_WAIT_US 1000000

// The number of dropped frames from which the output hints at the realtime option, when
// it has dropped more frames than it has sent.
#define DROPS_FOR_HINT 50

/*
 * The SDI output has two parts.
 *
 * The writer is outpchannel_write_packet(). It puts each packet into the packer's
 * pairing and notes when an image arrived. It does not touch the card.
 *
 * The sender is a thread. It alone calls the card. It gives the card a frame for every
 * place on the cable, and it builds each frame in the room that the card lends.
 *
 * With the realtime option, a frame is due on the cable at its timestamp plus the
 * reference point plus the delay. The card starts when the output opens, with black
 * frames, so that it knows its frame grid before the first image arrives. For every
 * place the sender then decides with ff_dektec_sched_place(): the oldest frame is
 * dropped as too old, it goes into the place, or the place gets a filler frame.
 *
 * Without the option the source may be faster than the card, as a file is. There is no
 * due time: every frame goes out once, in order, when it is complete, and the writer
 * waits when the pairing is full. The card starts when it holds the reserve.
 */

/* A time of the card's clock in nanoseconds. */
static int64_t tod_ns(DtTimeOfDay time)
{
    return (int64_t)time.Seconds * 1000000000 + time.Nanoseconds;
}

/* The timestamp of a frame in nanoseconds: its number times the frame period. */
static int64_t frame_time_ns(const DekTecMuxContext *context, int64_t frame)
{
    return av_rescale(frame, context->frame_rate.den * (int64_t)1000000000,
                      context->frame_rate.num);
}

/*
 * Get the number of complete frames that the card holds and has not started to send,
 * whether it has room for one more, and how many it can hold.
 */
static int card_level(AVFormatContext *s, int *frames, int *has_room, int *capacity)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    int fifo_size, fifo_load;
    unsigned int result;

    result = DtOutpChannel_GetFifoSize(context->output, &fifo_size);
    if (result == DTAPI_OK)
        result = DtOutpChannel_GetFifoLoad(context->output, &fifo_load);
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not get fifo load from DtOutpChannel\n");
        return AVERROR(EIO);
    }
    *frames = fifo_load / context->raw_frame_size;
    *capacity = fifo_size / context->raw_frame_size;
    *has_room = (int64_t)fifo_load + context->raw_frame_size <= fifo_size;
    return 0;
}

/* The reserve in frames, which is no more than the card can hold. */
static int card_reserve(AVFormatContext *s, int capacity)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    int reserve = FFMIN(context->reserve, capacity);

    if (reserve < context->reserve && !context->warned_reserve) {
        av_log(s, AV_LOG_WARNING, "The card holds no more than %d frames; the reserve "
               "is %d frames, not %d\n", capacity, reserve, context->reserve);
        context->warned_reserve = 1;
    }
    return reserve;
}

/* Let the card start to send. It must hold a frame. */
static int start_card(AVFormatContext *s)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    unsigned int result;

    result = DtOutpChannel_SetTxControl(context->output, DTAPI_TXCTRL_SEND);
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not set TX control to SEND: %s\n",
               DtapiResult2Str(result));
        return AVERROR(EIO);
    }
    context->is_sending = 1;
    context->is_first = 1;
    context->start_us = av_gettime_relative();
    return 0;
}

/*
 * Find out whether the card ran out of frames, and if so make it hold, so that it can
 * start again as it started. Return 1 when it ran out, 0 when not.
 *
 * While frames are built in its buffer the channel fills in nothing: a frame that comes
 * too late leaves the card without data, and the receiver loses the signal. The
 * formatter reports that while it runs; a card that ran dry altogether reports it on
 * its DMA side only. The card then goes on when frames come again, on a frame grid of
 * its own, and in 3G level B with each picture possibly in the other field. So the
 * frames in the FIFO are dropped, and the card holds until it is filled again.
 */
static int check_underflow(AVFormatContext *s)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    int flags = 0, latched = 0;
    unsigned int result;

    result = DtOutpChannel_GetFlags(context->output, &flags, &latched);
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not get flags from DtOutpChannel\n");
        return AVERROR(EIO);
    }
    if ((latched & (DTAPI_TX_FIFO_UFL | DTAPI_TX_DMA_UFL)) == 0)
        return 0;
    TIMED_LOG(s, AV_LOG_WARNING, "The card ran out of frames to send before frame "
              "%"PRId64": holding and starting again\n", context->frames_sent);
    av_log(s, AV_LOG_VERBOSE, "The underflow was reported by %s\n",
           (latched & DTAPI_TX_FIFO_UFL) && (latched & DTAPI_TX_DMA_UFL) ?
           "the formatter and the DMA" :
           (latched & DTAPI_TX_FIFO_UFL) ? "the formatter" : "the DMA");
    context->total_underflows++;
    result = DtOutpChannel_ClearFifo(context->output);
    if (result == DTAPI_OK)
        result = DtOutpChannel_SetTxControl(context->output, DTAPI_TXCTRL_HOLD);
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not start DtOutpChannel again: %s\n",
               DtapiResult2Str(result));
        return AVERROR(EIO);
    }
    context->is_sending = 0;
    return 1;
}

/* Take room for a frame from the card, into the packer's view. */
static int acquire_frame(AVFormatContext *s)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    unsigned int result;

    result = DtOutpChannel_AcquireFrame(context->output,
                                        ff_sdi_packer_view(context->packer),
                                        LEND_TIMEOUT_MS);
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not take room for a frame from "
               "DtOutpChannel: %s\n", DtapiResult2Str(result));
        return AVERROR(EIO);
    }
    return 0;
}

/* Hand the card the frame that was built in the packer's view. */
static int commit_frame(AVFormatContext *s)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    unsigned int result;

    result = DtOutpChannel_CommitFrame(context->output,
                                       ff_sdi_packer_view(context->packer));
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not hand DtOutpChannel the frame: %s\n",
               DtapiResult2Str(result));
        return AVERROR(EIO);
    }
    return 0;
}

/*
 * Hand the card the next frame of the source. The lock is held only while the frame's
 * parts are taken out of the pairing, not while the frame is built. A frame that the
 * builder refuses goes out black, because the card lends no new room until this room is
 * handed back.
 */
static int send_frame(AVFormatContext *s)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    int ret = acquire_frame(s);
    int taken;

    if (ret < 0)
        return ret;
    pthread_mutex_lock(&context->lock);
    taken = ff_sdi_packer_take(context->packer);
    ff_dektec_ref_sent(&context->ref);
    pthread_cond_signal(&context->wake_writer);
    pthread_mutex_unlock(&context->lock);
    if (taken < 0)
        ff_sdi_packer_build_black(context->packer);
    else
        ff_sdi_packer_build_taken(context->packer);
    ret = commit_frame(s);
    if (ret < 0)
        return ret;
    if (taken < 0)
        return taken;
    context->frames_sent++;
    context->last_frame_us = av_gettime_relative();
    return 0;
}

/*
 * Hand the card a filler frame for a place that has no frame of the source: the last
 * frame again, with silence and without its data, or a black frame when there is no
 * last frame or it is older than REPEAT_US.
 */
static int send_filler(AVFormatContext *s)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    int is_black = context->last_frame_us == 0 ||
                   av_gettime_relative() - context->last_frame_us > REPEAT_US;
    int ret = acquire_frame(s);

    if (ret < 0)
        return ret;
    if (is_black) {
        ff_sdi_packer_build_black(context->packer);
        context->black_frames++;
    } else {
        ff_sdi_packer_build_again(context->packer);
        context->repeated_frames++;
    }
    return commit_frame(s);
}

/* Drop the oldest frame of the source, which is too old to go out. */
static int drop_frame(AVFormatContext *s)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    int is_behind = 0;
    int ret;

    pthread_mutex_lock(&context->lock);
    ret = ff_sdi_packer_drop(context->packer);
    if (ret >= 0)
        is_behind = ff_dektec_ref_dropped(&context->ref, context->frame_ns);
    pthread_cond_signal(&context->wake_writer);
    pthread_mutex_unlock(&context->lock);
    if (ret < 0)
        return ret;
    context->dropped_frames++;
    if (context->dropped_frames >= DROPS_FOR_HINT &&
        context->dropped_frames > context->frames_sent && !context->warned_realtime) {
        av_log(s, AV_LOG_WARNING, "%"PRId64" frames arrived too old to go out and were "
               "dropped, more than were sent. A source that is faster than real time, "
               "such as a file read without -re, needs -realtime 0\n",
               context->dropped_frames);
        context->warned_realtime = 1;
    }
    if (is_behind) {
        // The next frame goes into the place nearest to its new due time
        context->is_first = 1;
        TIMED_LOG(s, AV_LOG_WARNING, "The source fell behind: every frame of %d ms was "
                  "too old and was dropped. The delay now counts from the frames as "
                  "they arrive\n", FF_DEKTEC_BEHIND_NS / 1000000);
    }
    return 0;
}

/* Let the sender sleep until a packet arrives, and at most SENDER_SLEEP_US. */
static void sender_wait(DekTecMuxContext *context)
{
    int64_t until = av_gettime() + SENDER_SLEEP_US;
    struct timespec time = { .tv_sec = until / 1000000,
                             .tv_nsec = until % 1000000 * 1000 };

    pthread_mutex_lock(&context->lock);
    pthread_cond_timedwait(&context->wake_sender, &context->lock, &time);
    pthread_mutex_unlock(&context->lock);
}

/*
 * The sender with the realtime option. It keeps the reserve of frames in the card. When
 * the card holds fewer, it fills the next place on the cable: with the oldest frame of
 * the source when that is due there, or with a filler frame.
 */
static int send_realtime(AVFormatContext *s)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;

    for (;;) {
        DtTimeOfDay time = { 0 };
        int level, has_room, capacity, reserve, no_more, has_ref, is_known, what;
        int64_t oldest, ref = 0, now_us, now_ns, place_ns, due_ns = 0;
        int ret = card_level(s, &level, &has_room, &capacity);

        if (ret < 0)
            return ret;
        reserve = card_reserve(s, capacity);
        if (!context->is_sending) {
            // The card starts with the reserve of filler frames
            ret = level < reserve && has_room ? send_filler(s) : start_card(s);
            if (ret < 0)
                return ret;
            continue;
        }
        ret = check_underflow(s);
        if (ret < 0)
            return ret;
        if (ret > 0)
            continue;

        now_us = av_gettime_relative();
        pthread_mutex_lock(&context->lock);
        no_more = context->no_more;
        oldest = ff_sdi_packer_oldest_frame(context->packer);
        has_ref = ff_dektec_ref_get(&context->ref, now_us * 1000, &ref);
        pthread_mutex_unlock(&context->lock);
        if (no_more && oldest == INT64_MIN)
            return 0;
        if (level >= reserve || !has_room) {
            sender_wait(context);
            continue;
        }

        // The next place on the cable. The card's clock and the system's clock are read
        // together, to convert the arrival times, which the writer notes on the
        // system's clock.
        if (DtDevice_GetTimeOfDay(context->device, &time) != DTAPI_OK) {
            av_log(s, AV_LOG_ERROR, "Could not get the time of the card\n");
            return AVERROR(EIO);
        }
        now_ns = tod_ns(time);
        now_us = av_gettime_relative();
        is_known = DtOutpChannel_GetNextFrameTime(context->output, &time) == DTAPI_OK;
        place_ns = tod_ns(time);
        if (!is_known && now_us - context->start_us > GRID_WAIT_US) {
            // A card that does not tell its frame grid
            place_ns = now_ns + level * context->frame_ns;
            is_known = 1;
        }

        what = FF_DEKTEC_PLACE_FILL;
        if (oldest != INT64_MIN && no_more) {
            // The frames that remain at the end of the stream go out in order
            what = FF_DEKTEC_PLACE_TAKE;
            is_known = 0;
        } else if (oldest != INT64_MIN && has_ref && is_known) {
            due_ns = frame_time_ns(context, oldest) + ref + (now_ns - now_us * 1000) +
                     context->delay_ns;
            what = ff_dektec_sched_place(due_ns, place_ns, context->frame_ns,
                                         context->is_first);
        }
        av_log(s, AV_LOG_TRACE, "At %"PRId64" us: the card holds %d of %d frames, "
               "the grid is %s, frame %"PRId64" is due %"PRId64" us after the place: %s\n",
               now_us, level, capacity, is_known ? "known" : "not known",
               oldest == INT64_MIN ? -1 : oldest, (due_ns - place_ns) / 1000,
               what == FF_DEKTEC_PLACE_DROP ? "drop" :
               what == FF_DEKTEC_PLACE_TAKE ? "take" : "fill");
        if (what == FF_DEKTEC_PLACE_DROP) {
            ret = drop_frame(s);
        } else if (what == FF_DEKTEC_PLACE_TAKE) {
            ret = send_frame(s);
            context->is_first = 0;
            if (is_known) {
                int64_t offset = place_ns - due_ns;

                context->offset_min = FFMIN(context->offset_min, offset);
                context->offset_max = FFMAX(context->offset_max, offset);
                context->offset_sum += offset;
                context->offset_count++;
            }
        } else {
            ret = send_filler(s);
        }
        if (ret < 0)
            return ret;
    }
}

/*
 * The sender without the realtime option. Every frame goes to the card once, in order,
 * when it is complete and the card has room. The card starts when it holds the reserve,
 * and starts again that way after it ran out of frames.
 */
static int send_in_order(AVFormatContext *s)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;

    for (;;) {
        int level, has_room, capacity, reserve, no_more, ready;
        int ret = card_level(s, &level, &has_room, &capacity);

        if (ret < 0)
            return ret;
        reserve = card_reserve(s, capacity);
        if (context->is_sending) {
            ret = check_underflow(s);
            if (ret < 0)
                return ret;
            if (ret > 0)
                continue;
        }

        pthread_mutex_lock(&context->lock);
        no_more = context->no_more;
        // At the end of the stream a frame no longer waits for its audio and its data
        ready = ff_sdi_packer_ready(context->packer,
                                    no_more ? SDI_PAIR_FLUSH : SDI_PAIR_WAIT);
        pthread_mutex_unlock(&context->lock);
        if (ready < 0)
            return ready;

        if (ready && has_room) {
            ret = send_frame(s);
        } else if (!context->is_sending && level > 0 &&
                   (level >= reserve || !has_room || (no_more && !ready))) {
            ret = start_card(s);
        } else if (no_more && !ready) {
            return 0;
        } else {
            sender_wait(context);
            ret = 0;
        }
        if (ret < 0)
            return ret;
    }
}

/* The sender's thread. Its error, if any, is for the writer to return. */
static void *sender_thread(void *arg)
{
    AVFormatContext *s = arg;
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    int ret = context->realtime ? send_realtime(s) : send_in_order(s);

    pthread_mutex_lock(&context->lock);
    context->sender_error = ret;
    context->sender_done = 1;
    pthread_cond_broadcast(&context->wake_writer);
    pthread_mutex_unlock(&context->lock);
    return NULL;
}

/* Start the sender. */
static int start_sender(AVFormatContext *s)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    int ret;

    ret = pthread_mutex_init(&context->lock, NULL);
    if (ret)
        return AVERROR(ret);
    ret = pthread_cond_init(&context->wake_sender, NULL);
    if (ret) {
        pthread_mutex_destroy(&context->lock);
        return AVERROR(ret);
    }
    ret = pthread_cond_init(&context->wake_writer, NULL);
    if (ret) {
        pthread_cond_destroy(&context->wake_sender);
        pthread_mutex_destroy(&context->lock);
        return AVERROR(ret);
    }
    context->has_lock = 1;
    ret = pthread_create(&context->sender, NULL, sender_thread, s);
    if (ret)
        return AVERROR(ret);
    context->has_sender = 1;
    return 0;
}

/*
 * Tell the sender that no packet follows, and wait until it has sent the frames that
 * remain. Return the sender's error, or 0.
 */
static int stop_sender(AVFormatContext *s)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    int ret = 0;

    if (context->has_sender) {
        pthread_mutex_lock(&context->lock);
        context->no_more = 1;
        pthread_cond_signal(&context->wake_sender);
        pthread_mutex_unlock(&context->lock);
        pthread_join(context->sender, NULL);
        context->has_sender = 0;
        ret = context->sender_error;
    }
    if (context->has_lock) {
        pthread_cond_destroy(&context->wake_writer);
        pthread_cond_destroy(&context->wake_sender);
        pthread_mutex_destroy(&context->lock);
        context->has_lock = 0;
    }
    return ret;
}

/* Log what the output sent, on one line. */
static void log_stats(AVFormatContext *s)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    const SdiPairStats *stats = ff_sdi_packer_stats(context->packer);
    int64_t n = FFMAX(context->offset_count, 1);

    av_log(s, AV_LOG_VERBOSE, "Sent: frames=%"PRId64" dropped=%"PRId64" black=%"PRId64
           " repeated=%"PRId64" underflows=%"PRId64" silent_frames=%"PRId64
           " late_data=%"PRId64" writer_wait_us=%"PRId64"\n", context->frames_sent,
           context->dropped_frames, context->black_frames, context->repeated_frames,
           context->total_underflows, stats->silent_frames, stats->late_data,
           context->writer_wait_us);
    if (context->offset_count > 0)
        av_log(s, AV_LOG_VERBOSE, "Frames started on the cable this long after they "
               "were due, in microseconds: offset_min=%"PRId64" offset_avg=%"PRId64
               " offset_max=%"PRId64"\n", context->offset_min / 1000,
               context->offset_sum / n / 1000, context->offset_max / 1000);
}

#if HAVE_INTRINSICS_SSE2
static void pack_and_store(__m128i symbols, uint8_t* dst)
{
    #define Z (uint8_t)0x80
    __m128i multiplier = _mm_set_epi16(64, 16, 4, 1, 64, 16, 4, 1);
    __m128i shuffle_even = _mm_set_epi8(Z, Z, Z, Z, Z, Z, Z, 13, 12, 9, 8, Z, 5, 4, 1, 0);
    __m128i shuffle_odd = _mm_set_epi8(Z, Z, Z, Z, Z, Z, 15, 14, 11, 10, Z, 7, 6, 3, 2, Z);
    __m128i symbols_even, symbols_odd;

    symbols = _mm_mullo_epi16(symbols, multiplier);
    symbols_even = _mm_shuffle_epi8(symbols, shuffle_even);
    symbols_odd = _mm_shuffle_epi8(symbols, shuffle_odd);
    _mm_storeu_si128((__m128i*)dst, _mm_or_si128(symbols_even, symbols_odd));
    #undef Z
}
#endif

// Packs planes into a line of 10-bit symbols, least significant bit first in the order
// U Y V Y: with SSSE3 eight pixels at a time, and the rest, or all without SSSE3, two
// pixels, four symbols in five bytes, at a time.
static void write_10b_packed_line(const uint16_t *src_y, const uint16_t *src_u,
                                  const uint16_t *src_v, uint8_t *dst,
                                  int dst_size, int width)
{
#if HAVE_INTRINSICS_SSE2
    int cpu_flags = av_get_cpu_flags();
    if (X86_SSSE3(cpu_flags)) {
        while (width >= 8 && dst_size >= 26) {
            __m128i y_symbols = _mm_loadu_si128((__m128i*)src_y); // 8 symbols
            __m128i u_symbols = _mm_loadl_epi64((__m128i*)src_u); // 4 symbols
            __m128i v_symbols = _mm_loadl_epi64((__m128i*)src_v); // 4 symbols

            __m128i uv_symbols = _mm_unpacklo_epi16(u_symbols, v_symbols); // Interleave U and V

            __m128i uyvy_lo = _mm_unpacklo_epi16(uv_symbols, y_symbols); // Interleave low part of UV and Y
            __m128i uyvy_hi = _mm_unpackhi_epi16(uv_symbols, y_symbols); // Interleave hi part of UV and Y

            pack_and_store(uyvy_lo, dst);
            dst += 10;
            dst_size -= 10;
            pack_and_store(uyvy_hi, dst);
            dst += 10;
            dst_size -= 10;

            src_y += 8;
            src_u += 4;
            src_v += 4;
            width -= 8;
        }
        while (width >= 8 && dst_size >= 20) {
            uint8_t buffer[16];
            __m128i y_symbols = _mm_loadu_si128((__m128i*)src_y); // 8 symbols
            __m128i u_symbols = _mm_loadl_epi64((__m128i*)src_u); // 4 symbols
            __m128i v_symbols = _mm_loadl_epi64((__m128i*)src_v); // 4 symbols

            __m128i uv_symbols = _mm_unpacklo_epi16(u_symbols, v_symbols); // Interleave U and V

            __m128i uyvy_lo = _mm_unpacklo_epi16(uv_symbols, y_symbols); // Interleave low part of UV and Y
            __m128i uyvy_hi = _mm_unpackhi_epi16(uv_symbols, y_symbols); // Interleave hi part of UV and Y

            pack_and_store(uyvy_lo, dst);
            dst += 10;
            dst_size -= 10;
            pack_and_store(uyvy_hi, buffer);
            memcpy(dst, buffer, 10);
            dst += 10;
            dst_size -= 10;

            src_y += 8;
            src_u += 4;
            src_v += 4;
            width -= 8;
        }
    }
#endif
    while (width >= 2 && dst_size >= 5) {
        uint64_t bits = (uint64_t)(*src_u++ & 0x3FF) | (uint64_t)(src_y[0] & 0x3FF) << 10 |
                        (uint64_t)(*src_v++ & 0x3FF) << 20 | (uint64_t)(src_y[1] & 0x3FF) << 30;
        for (int i = 0; i < 5; i++)
            dst[i] = (uint8_t)(bits >> 8 * i);
        src_y += 2;
        dst += 5;
        dst_size -= 5;
        width -= 2;
    }
}

// Both the source and destination picture are AV_PIX_FMT_UYVY422
static void copy_8b(const AVFrame *src, AvFifo_Frame *dst)
{
    int src_linesize = src->linesize[0];
    uint8_t *src_data = src->data[0];
    int dst_linesize = src->width * 2;
    uint8_t *dst_data = dst->Data;
    for (int y = 0; y < src->height; y++) {
        memcpy(dst_data, src_data, dst_linesize);
        src_data += src_linesize;
        dst_data += dst_linesize;
    }
}

// Both the source and destination picture are AV_PIX_FMT_UYVY422
static void copy_interlaced_8b(const AVFrame *src, AvFifo_Frame *field0, AvFifo_Frame *field1)
{
    int dst_linesize[4] = {src->width * 2, 0, 0, 0};
    uint8_t *src_data = src->data[0];
    uint8_t *dst_data[2] = {field0->Data, field1->Data};
    int dst_size[2] = {(int)field0->Size, (int)field1->Size};
    int field_height = src->height / 2;
    for (int y = 0; y < field_height; y++) {
        for (int i = 0; i < 2; i++) {
            memcpy(dst_data[i], src_data, src->width * 2);
            src_data += src->linesize[0];
            dst_data[i] += dst_linesize[0];
            dst_size[i] -= dst_linesize[0];
        }
    }
}

// The source picture is AV_PIX_FMT_YUV422P10LE and the destination picture is
// YUV 422 10b packed
static void copy_10b(const AVFrame *src, AvFifo_Frame *dst)
{
    int dst_linesizes[4] = {(10 * src->width * 2) / 8, 0, 0, 0};
    uint8_t *src_y = src->data[0];
    uint8_t *src_u = src->data[1];
    uint8_t *src_v = src->data[2];
    uint8_t *dst_data = dst->Data;
    for (int y = 0; y < src->height; y++) {
        write_10b_packed_line((const uint16_t *)src_y, (const uint16_t *)src_u,
                              (const uint16_t *)src_v, dst_data,
                              dst_linesizes[0], src->width);
        src_y += src->linesize[0];
        src_u += src->linesize[1];
        src_v += src->linesize[2];
        dst_data += dst_linesizes[0];
    }
}

// The source picture is AV_PIX_FMT_YUV422P10LE and the destination picture is
// YUV 422 10b packed
static void copy_interlaced_10b(const AVFrame *src, AvFifo_Frame *field0, AvFifo_Frame *field1)
{
    int dst_linesizes[4] = {(10 * src->width * 2) / 8, 0, 0, 0};
    uint8_t *src_y = src->data[0];
    uint8_t *src_u = src->data[1];
    uint8_t *src_v = src->data[2];
    uint8_t *dst[2] = {field0->Data, field1->Data};
    int field_height = src->height / 2;
    for (int y = 0; y < field_height; y++) {
        for (int i = 0; i < 2; i++) {
            write_10b_packed_line(
                (const uint16_t *)src_y, (const uint16_t *)src_u,
                (const uint16_t *)src_v, dst[i], dst_linesizes[0], src->width);
            src_y += src->linesize[0];
            src_u += src->linesize[1];
            src_v += src->linesize[2];
            dst[i] += dst_linesizes[0];
        }
    }
}

static DtTimeOfDay avfifo_pts_to_tod(int64_t pts)
{
    DtTimeOfDay tod = {pts / 1000000000, pts % 1000000000};
    return tod;
}

static int64_t avfifo_tod_to_pts(const DtTimeOfDay *tod)
{
    return (((int64_t)tod->Seconds) * 1000000000) + tod->Nanoseconds;
}

static void trace_pts_ptp(void *ctx, const AvFifo_Frame *frame,
                          const DtDevice *device, int stream_idx)
{
    unsigned int result = 0;
    DtTimeOfDay ptp = {0};
    int64_t delta = 0;

    result = DtDevice_GetTimeOfDay(device, &ptp);
    if (result != DTAPI_OK) {
        const char *message = ff_dektec_avfifo_result_to_string(result);
        av_log(ctx, AV_LOG_ERROR, "Error getting time of day: %s\n", message);
    }
    delta = avfifo_tod_to_pts(&frame->ToD) - avfifo_tod_to_pts(&ptp);
    av_log(ctx, AV_LOG_TRACE,
           "frame_tod[%d]=(%" PRIu32 ", %" PRIu32 "), frame_rtp[%d]=%" PRIu32
           ", ptp=(%" PRIu32 ", %" PRIu32 "), delta=%" PRId64 "\n",
           stream_idx, frame->ToD.Seconds, frame->ToD.Nanoseconds, stream_idx,
           frame->RtpTime, ptp.Seconds, ptp.Nanoseconds, delta);
    if (delta < 0) {
        av_log(ctx, AV_LOG_WARNING, "Frame dropped!\n");
    }
}

/*
 * Waits until there is space in the FIFO. Returns 0 if there is space in the
 * FIFO and returns 1 on timeout. And -1 on error.
 */
static int wait_for_fifo_space(AVFormatContext *s, const AvFifo_TxFifo *fifo, int64_t pts)
{
    DekTecMuxContext* context = (DekTecMuxContext*)s->priv_data;
    int max_fifo_size = 0;

    max_fifo_size = AvFifo_TxFifo_GetMaxSize(fifo);
    while (AvFifo_TxFifo_GetFifoLoad(fifo) >= max_fifo_size) {
        unsigned int result = 0;
        DtTimeOfDay tod = {0};
        int64_t ptp = 0;

        result = DtDevice_GetTimeOfDay(context->device, &tod);
        if (result != DTAPI_OK) {
            const char *message = ff_dektec_avfifo_result_to_string(result);
            av_log(s, AV_LOG_ERROR, "Error getting time of day: %s\n", message);
            return -1;
        }
        ptp = (((int64_t)tod.Seconds) * 1000000000) + tod.Nanoseconds;
        if (pts >= ptp) {
            av_usleep(1000);
        } else {
            av_log(s, AV_LOG_ERROR,
                   "Dropping packet: FIFO full and pts < ptp\n");
            return 1;
        }
    }
    return 0;
}

static const char *get_audio_format_string(St2110_AudioFormat format)
{
    switch (format) {
    case St2110_AudioFormat_L16BE:
        return "l16be";
    case St2110_AudioFormat_L24BE:
        return "l24be";
    case St2110_AudioFormat_Raw:
        return "raw";
    default:
        return "invalid";
    }
}

/*
FIELDRATE!
 * Convert time of day to an aligned timestamp in nanoseconds.
 */
static int64_t avfifo_pts_to_grid_video(int64_t pts, AVRational rate)
{
    FrameRate field_rate = {rate.num, rate.den};
    DtTimeOfDay tod = {0};
    tod = avfifo_pts_to_tod(pts);
    tod = Tod2Grid_Video(&tod, &field_rate);
    return avfifo_tod_to_pts(&tod);
}

/*
FIELDRATE!
 * Convert time of day to an aligned timestamp in nanoseconds.
 */
static int64_t avfifo_pts_to_grid_audio(int64_t pts, int sample_rate)
{
    DtTimeOfDay tod = {0};
    tod = avfifo_pts_to_tod(pts);
    tod = Tod2Grid_Audio(&tod, sample_rate);
    return avfifo_tod_to_pts(&tod);
}

static void avfifo_write_pts_video(int64_t pts, AvFifo_Frame *frame,
                                   AVRational rate)
{
    DtTimeOfDay tod = {0};
    DtTimeOfDay aligned_tod = {0};
    FrameRate frame_rate = {rate.num, rate.den};
    uint32_t rtp_time = 0;

    tod = avfifo_pts_to_tod(pts);
    aligned_tod = Tod2Grid_Video(&tod, &frame_rate);
    rtp_time = Tod2Rtp_Video(&aligned_tod);

    frame->ToD = aligned_tod;
    frame->RtpTime = rtp_time;
}

static void avfifo_write_pts_audio(int64_t pts, AvFifo_Frame *frame,
                                   int sample_rate)
{
    DtTimeOfDay tod = {0};
    uint32_t rtp_time = 0;

    tod = avfifo_pts_to_tod(pts);
    rtp_time = Tod2Rtp_Audio(&tod, sample_rate);

    frame->ToD = tod;
    frame->RtpTime = rtp_time;
}

/**
 * Init scaling context if required
 * @param s   muxer context
 * @param ctx dekTec muxer context
 * @param st  video stream that should be scaled/converted
 * 
 * @return returns 0 if no scaling is required (input and output parameters are
 *         identical), 1 if the scaling context is initialized and <0 for error.
 */
static int init_scaler(AVFormatContext *s, DekTecMuxContext *ctx, AVStream *st)
{
    int src_width = st->codecpar->width;
    int src_height = st->codecpar->height;
    int src_format = st->codecpar->format;
    int dst_width = src_width;
    int dst_height = src_height;

    if (ctx->pf == -1) {
        if (src_format == AV_PIX_FMT_UYVY422)
            ctx->dst_format = AV_PIX_FMT_UYVY422;
        else
            ctx->dst_format = AV_PIX_FMT_YUV422P10LE;
    }
    else if (ctx->pf == 8)
        ctx->dst_format = AV_PIX_FMT_UYVY422;
    else if (ctx->pf == 10)
        ctx->dst_format = AV_PIX_FMT_YUV422P10LE;
    else {
        av_log(s, AV_LOG_ERROR, "Invalid pf argument: %d\n", ctx->pf);
        return AVERROR(EINVAL);
    }

    if (src_width == dst_width && src_height == dst_height &&
        src_format == ctx->dst_format)
        return 0;

    ctx->scale_context = sws_getContext(src_width, src_height, src_format,
                                        dst_width, dst_height, ctx->dst_format,
                                        SWS_BICUBIC, NULL, NULL, NULL);
    if (ctx->scale_context == NULL) {
        av_log(s, AV_LOG_ERROR, "Cannot initialize the swscale context\n");
        return AVERROR(EINVAL);
    } else {
        ctx->scale_frame = av_frame_alloc();
        ctx->scale_frame->format = ctx->dst_format;
        ctx->scale_frame->width = dst_width;
        ctx->scale_frame->height = dst_height;
        av_frame_get_buffer(ctx->scale_frame, 0);

        av_log(s, AV_LOG_DEBUG, "Auto scale from (%dx%d, %s) to (%dx%d, %s)\n",
               src_width, src_height, av_get_pix_fmt_name(src_format),
               dst_width, dst_height, av_get_pix_fmt_name(ctx->dst_format));
    }
    return 1;
}

static int outpchannel_write_header(AVFormatContext *s)
{
    DekTecMuxContext* context = (DekTecMuxContext*)s->priv_data;
    unsigned int result = 0;
    int ret = 0;
    const int tx_mode = DTAPI_TXMODE_SDI_FULL | DTAPI_TXMODE_SDI_10B;
    AVStream *video_stream = NULL;
    AVStream *audio_stream = NULL;
    int io_standard = 0;
    int sub_value = 0;
    StandardOption option;
    SdiFormat standard = 0;
    const struct SdiInfo *sdi_info;
    int vid_std;
    size_t raw_frame_size;
    AVRational rate;

    av_log(s, AV_LOG_INFO, "DekTec write header: %s\n", s->url);

    result = DtDevice_SetToOutput(context->device, context->port);
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not set port %d to output\n", context->port);
        return -1;
    }

    context->output = DtOutpChannel_Alloc();
    if (!context->output) {
        av_log(s, AV_LOG_ERROR, "Could not allocate DtOutpChannel\n");
        return -1;
    }

    result = DtOutpChannel_AttachToPort(context->output, context->device, context->port);
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not attach output channel to %"PRId64" port %d\n", context->serial_number, context->port);
        return -1;
    }

    result = DtOutpChannel_SetTxControl(context->output, DTAPI_TXCTRL_IDLE);
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not set TX control to IDLE\n");
        return -1;
    }

    for (int i = 0; i < s->nb_streams; i++) {
        if (s->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            if (video_stream == NULL) {
                video_stream = s->streams[i];
                break;
            }
        }
    }

    ret = av_parse_standard_option(s, context->option_standard, &option);
    
    if (ret < 0)
        standard = av_find_matching_standard(s, NULL, video_stream);
    else
        standard = av_find_matching_standard(s, &option, video_stream);

    if (standard == SDI_FMT_NONE)
    {
        av_log(s, AV_LOG_ERROR, "Could not find matching standard\n");
        return -1;
    }

    sdi_info = av_sdi_info(standard);
    av_log(s, AV_LOG_DEBUG, "SDI standard: %s\n", sdi_info->name);

    vid_std = av_sdi_vidstd(sdi_info);
    av_log(s, AV_LOG_DEBUG, "vid_std=%d\n", vid_std);

    // Get the size of a raw frame of 10-bit symbols, which is how the FIFO stores a
    // frame. The output needs it to count the frames that the card holds.
    result = DtSdiView_RawFrameSize(vid_std, 10, &raw_frame_size);
    if (result == DTAPI_OK && raw_frame_size <= INT_MAX)
        context->raw_frame_size = (int)raw_frame_size;
    if (context->raw_frame_size <= 0) {
        av_log(s, AV_LOG_ERROR, "Could not get the size of a frame of %s\n",
               sdi_info->name);
        return AVERROR(EINVAL);
    }

    result = DtapiVidStd2IoStd(vid_std, ff_dektec_get_linkstd(standard), &io_standard,
                               &sub_value);
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not get IO standard\n");
        return -1;
    }

    result = DtOutpChannel_SetIoConfig(context->output, 1, io_standard, sub_value, -1, -1);
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not set IO config\n");
        return -1;
    }

    result = DtOutpChannel_SetTxMode(context->output, tx_mode, 0);
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not set TX mode\n");
        return -1;
    }

    result = DtOutpChannel_ClearFifo(context->output);
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not clear FIFO\n");
        return -1;
    }

    result = DtOutpChannel_SetTxControl(context->output, DTAPI_TXCTRL_HOLD);
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not set TX control to HOLD\n");
        return -1;
    }

    // CDTAPI's builder builds each frame in the card's buffer, without a copy, and
    // without the line CRCs, which the card fills in; the threads option gives it its
    // threads, as the channel converts nothing.
    for (int i = 0; i < s->nb_streams; i++) {
        if (s->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            audio_stream = s->streams[i];
            break;
        }
    }
    ret = ff_sdi_packer_alloc(&context->packer, s, sdi_info, context->threads, 0,
                              video_stream, audio_stream, -1);
    if (ret < 0)
        return ret;
    context->video_index = video_stream->index;

    // The reserve in frames, rounded up. A frame goes to the card that long before it
    // starts on the cable, and until then it waits in the pairing for its audio and its
    // data. So the delay is at least one frame more than the reserve, and no more than
    // the reserve and what the pairing holds.
    rate = av_sdi_rate(sdi_info->picture_rate);
    context->frame_rate = rate;
    context->frame_ns = av_rescale(1000000000, rate.den, rate.num);
    context->reserve = (int)av_rescale_rnd(context->reserve_ms, rate.num,
                                           rate.den * (int64_t)1000, AV_ROUND_UP);
    context->delay_ns = av_clip64(context->delay_ms * (int64_t)1000000,
                                  (context->reserve + 1) * context->frame_ns,
                                  (context->reserve + SDI_PAIR_MAX_IMAGES - 1) *
                                  context->frame_ns);
    if (context->realtime && context->delay_ns != context->delay_ms * (int64_t)1000000)
        av_log(s, AV_LOG_WARNING, "A delay of %d ms does not go with a reserve of %d ms "
               "in %s; the delay is %"PRId64" ms\n", context->delay_ms,
               context->reserve_ms, sdi_info->name, context->delay_ns / 1000000);
    context->offset_min = INT64_MAX;
    context->offset_max = INT64_MIN;
    ff_dektec_ref_init(&context->ref, REF_WINDOW_NS);

    // A frame waits for its ST 2038 data until a packet of a later frame arrives, or
    // until the pairing is full. With the realtime option it waits no longer than
    // until the card needs it.
    ret = ff_sdi_packer_find_anc_stream(context->packer, s, SDI_PAIR_MAX_IMAGES);
    if (ret < 0)
        return ret;
    if (context->realtime) {
        // An empty place gets the last frame again
        ret = ff_sdi_packer_keep_last(context->packer);
        if (ret < 0)
            return ret;
    }

    ret = start_sender(s);
    if (ret < 0)
        return ret;
    return 1;
}

static int outpchannel_write_packet(AVFormatContext *s, AVPacket *pkt)
{
    DekTecMuxContext* context = (DekTecMuxContext*)s->priv_data;
    int64_t start_us = av_gettime_relative();
    int64_t newest;
    int ret;

    pthread_mutex_lock(&context->lock);
    // A source that is faster than the card waits here until the sender has taken a
    // frame. The pairing leaves out an image for which it has no room.
    while (pkt->stream_index == context->video_index && !context->sender_done &&
           ff_sdi_packer_is_full(context->packer))
        pthread_cond_wait(&context->wake_writer, &context->lock);
    ret = context->sender_done ? context->sender_error : 0;
    if (context->sender_done && ret == 0)
        ret = AVERROR(EIO);
    if (ret >= 0) {
        newest = ff_sdi_packer_newest_frame(context->packer);
        ret = ff_sdi_packer_add(context->packer, pkt);
        if (ret >= 0 && ff_sdi_packer_newest_frame(context->packer) != newest) {
            // A new image: note when it arrived against its timestamp
            int64_t now_ns = av_gettime_relative() * 1000;

            newest = ff_sdi_packer_newest_frame(context->packer);
            ff_dektec_ref_add(&context->ref, now_ns,
                              now_ns - frame_time_ns(context, newest));
        }
    }
    context->writer_wait_us = FFMAX(context->writer_wait_us,
                                    av_gettime_relative() - start_us);
    pthread_cond_signal(&context->wake_sender);
    pthread_mutex_unlock(&context->lock);
    return ret < 0 ? ret : 1;
}

static int outpchannel_write_trailer(AVFormatContext *s)
{
    DekTecMuxContext* context = (DekTecMuxContext*)s->priv_data;
    unsigned int result = 0;
    int ret;

    // The sender sends the frames that remain; those still waiting for their audio or
    // their data go out with what there is
    ret = stop_sender(s);
    if (ret < 0)
        av_log(s, AV_LOG_ERROR, "Could not send the last frames\n");
    log_stats(s);
    av_log(s, AV_LOG_INFO, "Total underflows: %"PRId64"\n", context->total_underflows);

    // Sends what the FIFO still holds before the channel stops. A card that never
    // started holds nothing to send.
    result = DtOutpChannel_Detach(context->output, context->is_sending
                                  ? DTAPI_WAIT_UNTIL_SENT : DTAPI_INSTANT_DETACH);
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not detach from DtOutpChannel\n");
        return -1;
    }

    result = DtDevice_Detach(context->device);
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not detach from DtDevice\n");
        return -1;
    }

    DtOutpChannel_Free(context->output);
    DtDevice_Free(context->device);

    ff_sdi_packer_free(&context->packer);
    return 1;
}

static int avfifo_init_txfifo(AVFormatContext *s, AvFifo_TxFifo **fifo, char *url)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    unsigned int result = 0;

    *fifo = AvFifo_TxFifo_Alloc();
    if (!*fifo) {
        av_log(s, AV_LOG_ERROR, "Could not allocate TxFifo\n");
        return -1;
    }
    result = AvFifo_TxFifo_Attach(*fifo, context->device, 1);
    if (result != DTAPI_OK) {
        const char *message = ff_dektec_avfifo_result_to_string(result);
        av_log(s, AV_LOG_ERROR, "Could not attach TxFifo: %s\n", message);
        return -1;
    }

    if (url) {
        AvFifo_IpPars ippars = {0};
        int ret = ff_dektec_parse_url(s, url, context->pt, &ippars);
        if (ret < 0)
            return ret;

        AvFifo_TxFifo_SetIpPars(*fifo, &ippars);
    } else {
        av_log(s, AV_LOG_ERROR, "Please provide url argument\n");
        return AVERROR(EINVAL);
    }

    return 1;
}

static int avfifo_configure_video(AVFormatContext *s, AvFifo_TxFifo *fifo, AVStream *st)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    unsigned int result = 0;
    int ret = 0;
    AVCodecParameters *par = st->codecpar;
    AVRational field_rate;
    St2110_VideoTiming timing;
    St2110_VideoPacking packing;
    St2110_TxConfigVideo video_config;
    int max_fifo_size = 0;

    if (context->pm == St2110_PackingMode_Block) {
        packing.OneLinePerPacket = 0;
        packing.PackingMode = St2110_PackingMode_Block;
        packing.PayloadSize = -1;
    } else if (context->pm == St2110_PackingMode_Line) {
        packing.OneLinePerPacket = 1;
        packing.PackingMode = St2110_PackingMode_General;
        packing.PayloadSize = context->ps;
    } else if (context->pm == St2110_PackingMode_General) {
        packing.OneLinePerPacket = 0;
        packing.PackingMode = St2110_PackingMode_General;
        packing.PayloadSize = context->ps;
    } else {
        av_log(s, AV_LOG_ERROR, "Invalid packing mode\n");
        return AVERROR(EINVAL);
    }

    field_rate = st->avg_frame_rate;
    if (par->field_order != AV_FIELD_PROGRESSIVE) {
        field_rate.num *= 2;
    }
    timing.Scheduling = context->sch;
    if (par->field_order == AV_FIELD_UNKNOWN ||
        par->field_order == AV_FIELD_PROGRESSIVE) {
        timing.VideoScanning = St2110_VideoScanning_Progressive;
        context->is_interlaced = 0;
        timing.Rate.Numerator = field_rate.num;
        timing.Rate.Denominator = field_rate.den;
        
        if (field_rate.den == 1)
            av_log(s, AV_LOG_VERBOSE, "Standard: %dp%d\n",par->height, field_rate.num);
        else
            av_log(s, AV_LOG_VERBOSE, "Standard: %dp%.2f\n",par->height, field_rate.num / (double)field_rate.den);
    } else if (par->field_order == AV_FIELD_TT ||
               par->field_order == AV_FIELD_TB) {
        timing.VideoScanning = St2110_VideoScanning_Interlaced;
        context->is_interlaced = 1;
        timing.Rate.Numerator = field_rate.num;
        timing.Rate.Denominator = field_rate.den;
        
        if (field_rate.den == 1)
            av_log(s, AV_LOG_VERBOSE, "Standard: %di%d\n",par->height, field_rate.num);
        else
            av_log(s, AV_LOG_VERBOSE, "Standard: %di%.2f\n",par->height, field_rate.num / (double)field_rate.den);
    } else {
        const char *field_order = "";
        if (par->field_order == AV_FIELD_BB)
            field_order = "bottom first";
        else if (par->field_order == AV_FIELD_BT)
            field_order = "bottom coded first (swapped)";
        else
            field_order = "unknown";

        av_log(s, AV_LOG_ERROR, "Field order not supported: %s\n", field_order);
        return AVERROR(EINVAL);
    }

    ret = init_scaler(s, context, st);
    if (ret < 0)
        return ret;

    if (context->dst_format == AV_PIX_FMT_UYVY422) {
        video_config.Format = St2110_TxFrameFormat_Uyvy422_8b;
        context->copy = copy_8b;
        context->copy_interlaced = copy_interlaced_8b;
    } else if (context->dst_format == AV_PIX_FMT_YUV422P10LE) {
        video_config.Format = St2110_TxFrameFormat_Uyvy422_10b;
        context->copy = copy_10b;
        context->copy_interlaced = copy_interlaced_10b;
    } else {
        av_log(s, AV_LOG_ERROR, "Pixel format %s not supported\n",
               av_get_pix_fmt_name(context->dst_format));
        return -1;
    }
    video_config.Packing = packing;
    video_config.Resolution.Width = par->width;
    video_config.Resolution.Height = par->height;
    video_config.Timing = timing;

    result = AvFifo_TxFifo_ConfigureVideo(fifo, &video_config);
    if (result != DTAPI_OK) {
        const char *message = ff_dektec_avfifo_result_to_string(result);
        av_log(s, AV_LOG_ERROR, "Could not configure video for TxFifo: %s\n", message);
        return -1;
    }

    max_fifo_size =
        av_rescale_q_rnd(context->max_buffer_time, context->time_scale,
                         av_inv_q(field_rate), AV_ROUND_UP);
    if (par->field_order == AV_FIELD_TT) {
        max_fifo_size *= 2;
    }
    AvFifo_TxFifo_SetMaxSize(fifo, max_fifo_size);
    av_log(s, AV_LOG_DEBUG, "Video max fifo size is %d\n", max_fifo_size);

    return 1;
}

static int avfifo_configure_audio(AVFormatContext *s, AvFifo_TxFifo *fifo, AVStream *st)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    unsigned int result = 0;
    AVCodecParameters *par = st->codecpar;
    int max_fifo_size = 0;
    St2110_TxConfigAudio audio_config;

    if (par->codec_id == AV_CODEC_ID_PCM_S16BE)
        audio_config.Format = St2110_AudioFormat_L16BE;
    else if (par->codec_id == AV_CODEC_ID_PCM_S24BE)
        audio_config.Format = St2110_AudioFormat_L24BE;
    else {
        av_log(s, AV_LOG_ERROR,
               "Audio format not supported: %s. Use either %s or %s\n",
               avcodec_descriptor_get(par->codec_id)->name,
               avcodec_descriptor_get(AV_CODEC_ID_PCM_S16BE)->name,
               avcodec_descriptor_get(AV_CODEC_ID_PCM_S24BE)->name);
        return AVERROR(EINVAL);
    }
    audio_config.NumChannels = par->ch_layout.nb_channels;
    audio_config.NumSamplesPerIpPacket = context->aspp;
    audio_config.SampleRate = par->sample_rate;

    av_log(s, AV_LOG_VERBOSE, "AudioConfig\n");
    av_log(s, AV_LOG_VERBOSE, "  Format=%s\n", get_audio_format_string(audio_config.Format));
    av_log(s, AV_LOG_VERBOSE, "  NumChannels=%d\n", audio_config.NumChannels);
    av_log(s, AV_LOG_VERBOSE, "  NumSamplesPerIpPacket=%d\n", audio_config.NumSamplesPerIpPacket);
    av_log(s, AV_LOG_VERBOSE, "  SampleRate=%d\n", audio_config.SampleRate);

    result = AvFifo_TxFifo_ConfigureAudio(fifo, &audio_config);
    if (result != DTAPI_OK) {
        const char *message = ff_dektec_avfifo_result_to_string(result);
        av_log(s, AV_LOG_ERROR, "Could not configure audio for TxFifo: %s\n",
               message);
        return -1;
    }

    max_fifo_size = av_rescale_q_rnd(
        context->max_buffer_time, context->time_scale,
        av_make_q(context->aspp, par->sample_rate), AV_ROUND_UP);
    AvFifo_TxFifo_SetMaxSize(fifo, max_fifo_size);
    av_log(s, AV_LOG_DEBUG, "Audio max fifo size is %d\n", max_fifo_size);

    return 1;
}

static int avfifo_write_video(AVFormatContext *s, AvFifo_TxFifo *fifo, AVPacket *pkt)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    unsigned int result = 0;
    int max_size = 0;
    const AVFrame *src;
    AVStream *st = s->streams[pkt->stream_index];
    AVCodecParameters *par = st->codecpar;
    int linesize = 0;
    int frame_size = 0;
    int field_size = 0;
    AVRational field_rate = st->avg_frame_rate;

    if (context->scale_context) {
        int ret = 0;
        const AVFrame *input = (const AVFrame *)pkt->data;

        ret = sws_scale(context->scale_context, (const uint8_t * const *)input->data, input->linesize, 0,
                        input->height, context->scale_frame->data,
                        context->scale_frame->linesize);
        if (ret <= 0)
            return ret;

        ret = av_frame_copy_props(context->scale_frame, input);
        if (ret != 0)
            return ret;

        src = context->scale_frame;
    } else {
        src = (const AVFrame *)pkt->data;
    }

    if (par->field_order != AV_FIELD_PROGRESSIVE) {
        field_rate.num *= 2;
    }

    if (context->dst_format == AV_PIX_FMT_UYVY422) {
        linesize = av_image_get_linesize(context->dst_format, par->width, 0);
    } else if (context->dst_format == AV_PIX_FMT_YUV422P10LE) {
        linesize = (10 * par->width * 2) / 8;
    }
    frame_size = par->height * linesize;
    field_size = frame_size / 2;

    max_size = AvFifo_TxFifo_GetMaxSize(fifo);
    while (AvFifo_TxFifo_GetFifoLoad(fifo) >= (max_size - 2)) {
        av_usleep(1000);
    }

    if (context->is_interlaced) {
        AvFifo_Frame *fields[2] = {0};
        for (int i = 0; i < 2; i++) {
            int64_t pts;
            
            fields[i] = AvFifo_TxFifo_GetFromMemPool(fifo, field_size);
            if (!fields[i]) {
                const char *message = ff_dektec_avfifo_result_to_string(DTAPI_E_EXCEPTION);
                av_log(s, AV_LOG_ERROR, "Could not get field from mem pool: %s\n", message);
                return -1;
            }
            pts = context->start_time[pkt->stream_index] + av_rescale_q(pkt->pts, st->time_base, context->time_scale);
            avfifo_write_pts_video(pts, fields[i], field_rate);
            if (i == 1) {
                int field_duration = av_rescale_q(1, av_inv_q(field_rate), context->time_scale);
                pts += field_duration;
                avfifo_write_pts_video(pts, fields[i], field_rate);
            }
            fields[i]->NumValidBytes = field_size;
            fields[i]->Field = i;
        }

        context->copy_interlaced(src, fields[0], fields[1]);

        trace_pts_ptp(s, fields[0], context->device, st->index);
        for (int i = 0; i < 2; i++) {
            result = AvFifo_TxFifo_Write(fifo, fields[i]);
            if (result != DTAPI_OK) {
                const char *message = ff_dektec_avfifo_result_to_string(result);
                av_log(s, AV_LOG_ERROR, "Could not write to TxFifo: %s\n", message);
                return -1;
            }
        }
    } else {
        int64_t pts;
        AvFifo_Frame *frame =
            AvFifo_TxFifo_GetFromMemPool(fifo, frame_size);
        if (!frame) {
            const char *message = ff_dektec_avfifo_result_to_string(DTAPI_E_EXCEPTION);
            av_log(s, AV_LOG_ERROR, "Could not read frame: %s\n", message);
            return -1;
        }

        pts = context->start_time[pkt->stream_index] + av_rescale_q(pkt->pts, st->time_base, context->time_scale);
        avfifo_write_pts_video(pts, frame, field_rate);
        frame->NumValidBytes = frame_size;
        frame->Field = 0;

        context->copy(src, frame);

        trace_pts_ptp(s, frame, context->device, st->index);
        result = AvFifo_TxFifo_Write(fifo, frame);
        if (result != DTAPI_OK) {
            const char *message = ff_dektec_avfifo_result_to_string(result);
            av_log(s, AV_LOG_ERROR, "Could not write to TxFifo: %s\n", message);
            return -1;
        }
    }
    return 1;
}

static int avfifo_write_audio(AVFormatContext *s, AvFifo_TxFifo *fifo, AVPacket *pkt)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    unsigned int result = 0;
    int ret = 0;
    AvFifo_Frame *frame = NULL;
    AVStream *st = s->streams[pkt->stream_index];
    AVCodecParameters *par = st->codecpar;
    int64_t pts = 0;

    pts = context->start_time[pkt->stream_index] +
                  av_rescale_q(pkt->pts, st->time_base, context->time_scale);

    ret = wait_for_fifo_space(s, fifo, pts);
    if (ret != 0)
        return ret;

    frame = AvFifo_TxFifo_GetFromMemPool(fifo, pkt->size);
    if (!frame) {
        const char *msg = ff_dektec_avfifo_result_to_string(DTAPI_E_EXCEPTION);
        av_log(s, AV_LOG_ERROR, "Could not get frame from pool: %s\n", msg);
        return -1;
    }

    avfifo_write_pts_audio(pts, frame, par->sample_rate);
    memcpy(frame->Data, pkt->data, FFMIN(pkt->size, frame->Size));
    frame->NumValidBytes = pkt->size;
    frame->Field = 0;

    trace_pts_ptp(s, frame, context->device, st->index);
    result = AvFifo_TxFifo_Write(fifo, frame);
    if (result != DTAPI_OK) {
        const char *message = ff_dektec_avfifo_result_to_string(result);
        av_log(s, AV_LOG_ERROR, "Could not write to TxFifo: %s\n", message);
        return -1;
    }

    return 1;
}

#if CONFIG_LIBCDTAPI_NMOS
/**
 * Open the NMOS node when nmos_registry is given, and register each stream's FIFO as a
 * sender: "video", and "audio 0", "audio 1" and so on.
 *
 * @return 0, or a negative AVERROR after logging why
 */
static int nmos_open(AVFormatContext *s)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    FFDektecNmosOptions options = { context->nmos_registry, context->nmos_label,
                                    context->nmos_host, context->nmos_port };
    int audio = 0;
    int ret;

    if (!context->nmos_registry || !*context->nmos_registry)
        return 0;
    ret = ff_dektec_nmos_open(s, &options, context->device, context->serial_number,
                              context->port, &context->nmos);
    for (int i = 0; i < s->nb_streams && ret >= 0; i++) {
        char name[32];
        if (!context->fifos[i])
            continue;
        if (s->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
            snprintf(name, sizeof(name), "video");
        else
            snprintf(name, sizeof(name), "audio %d", audio++);
        ret = ff_dektec_nmos_add_sender(context->nmos, context->fifos[i], i, name);
    }
    if (ret < 0)
        ff_dektec_nmos_close(&context->nmos);
    return ret;
}
#endif

static int avfifo_write_header(AVFormatContext *s)
{
    DekTecMuxContext* context = (DekTecMuxContext*)s->priv_data;
    unsigned int result = 0;
    int ret = 0;
    int audio_index = 0;
    int video_index = 0;

    context->start_tod.Seconds = 0;
    context->start_tod.Nanoseconds = 0;
    for (int i = 0; i < MAX_STREAMS; i++) {
        context->start_time[i] = -1;
    }
    context->max_buffer_time = 100000000;
    context->time_scale = av_make_q(1, 1000000000);

    context->fifos = av_malloc_array(s->nb_streams, sizeof(AvFifo_TxFifo*));
    for (int i = 0; i < s->nb_streams; i++) {
        AVStream *st = s->streams[i];
        AVCodecParameters *par = st->codecpar;
        if (par->codec_type == AVMEDIA_TYPE_VIDEO) {
            if (video_index >= MAX_VIDEO_STREAMS) {
                av_log(s, AV_LOG_WARNING, "Only %d video streams are supported\n", MAX_VIDEO_STREAMS);
                continue;
            }
            ret = avfifo_init_txfifo(s, &context->fifos[i], context->url_v);
            if (ret < 0) {
                return ret;
            }
            ret = avfifo_configure_video(s, context->fifos[i], st);
            if (ret < 0) {
                return ret;
            }
            video_index++;
        }
        else if (par->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (audio_index >= MAX_AUDIO_STREAMS) {
                av_log(s, AV_LOG_WARNING, "Only %d audio streams are supported\n", MAX_AUDIO_STREAMS);
                continue;
            }
            ret = avfifo_init_txfifo(s, &context->fifos[i], context->url_a[audio_index]);
            if (ret < 0) {
                return ret;
            }
            ret = avfifo_configure_audio(s, context->fifos[i], st);
            if (ret < 0) {
                return ret;
            }
            audio_index++;
        }
        else {
            av_log(s, AV_LOG_WARNING, "Unsupported stream type %s\n", av_get_media_type_string(par->codec_type));
        }

        if (context->fifos[i]) {
            result = AvFifo_TxFifo_Start(context->fifos[i]);
            if (result != DTAPI_OK) {
                const char *message = ff_dektec_avfifo_result_to_string(result);
                av_log(s, AV_LOG_ERROR, "Could not start TxFifo: %s\n", message);
                return -1;
            }
        }
    }

#if CONFIG_LIBCDTAPI_NMOS
    ret = nmos_open(s);
    if (ret < 0)
        return ret;
#endif
    return 1;
}

static int avfifo_write_packet(AVFormatContext *s, AVPacket *pkt)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    AvFifo_TxFifo *fifo = context->fifos[pkt->stream_index];
    AVStream *st = s->streams[pkt->stream_index];
    AVCodecParameters *par = st->codecpar;
    int ret = 0;

    if (!fifo) {
        return 1;
    }

#if CONFIG_LIBCDTAPI_NMOS
    // A sender that a controller disabled drops its packets until it is enabled again.
    ff_dektec_nmos_poll(context->nmos);
    if (!ff_dektec_nmos_sending(context->nmos, pkt->stream_index))
        return 0;
#endif

    if (context->start_tod.Seconds == 0 &&
        context->start_tod.Nanoseconds == 0) {
        int result = 0;

        result = DtDevice_GetTimeOfDay(context->device, &context->start_tod);
        if (result != DTAPI_OK) {
            const char *message = ff_dektec_avfifo_result_to_string(result);
            av_log(s, AV_LOG_ERROR, "Error getting time of day: %s\n", message);
            return AVERROR(EIO);
        }

        for (int i = 0; i < s->nb_streams; i++) {
            AVCodecParameters *par = s->streams[i]->codecpar;

            if (par->codec_type == AVMEDIA_TYPE_VIDEO) {
                AVRational field_rate = s->streams[i]->avg_frame_rate;
                if (par->field_order != AV_FIELD_PROGRESSIVE) {
                    field_rate.num *= 2;
                }
                context->start_time[i] = avfifo_tod_to_pts(&context->start_tod);
                context->start_time[i] += context->max_buffer_time;
                context->start_time[i] = avfifo_pts_to_grid_video(
                    context->start_time[i], field_rate);
            } else if (par->codec_type == AVMEDIA_TYPE_AUDIO) {
                context->start_time[i] = avfifo_tod_to_pts(&context->start_tod);
                context->start_time[i] += context->max_buffer_time;
                context->start_time[i] = avfifo_pts_to_grid_audio(
                    context->start_time[i], par->sample_rate);
            }
        }

        av_log(s, AV_LOG_TRACE, "start_tod=(%" PRIu32 ", %" PRIu32 ")\n",
            context->start_tod.Seconds, context->start_tod.Nanoseconds);
        for (int i = 0; i < s->nb_streams; i++) {
            DtTimeOfDay tod = {0};
            if (context->start_time[i] >= 0) {
                tod = avfifo_pts_to_tod(context->start_time[i]);
            }
            av_log(s, AV_LOG_TRACE,
                "start_time[%d]=(%" PRIu32 ", %" PRIu32 "), delta=(%" PRIu32
                ", %" PRIu32 ")\n",
                i, tod.Seconds, tod.Nanoseconds,
                tod.Seconds - context->start_tod.Seconds,
                tod.Nanoseconds - context->start_tod.Nanoseconds);
        }
    }

    av_log(s, AV_LOG_TRACE, "pts[%d]=%" PRId64 "\n", st->index,
                    av_rescale_q(pkt->pts, st->time_base, context->time_scale));
    if (par->codec_type == AVMEDIA_TYPE_VIDEO) {
        ret = avfifo_write_video(s, fifo, pkt);
    } else if (par->codec_type == AVMEDIA_TYPE_AUDIO) {
        ret = avfifo_write_audio(s, fifo, pkt);
    }

    return ret;
}

static int avfifo_write_trailer(AVFormatContext *s)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    unsigned int result = 0;

#if CONFIG_LIBCDTAPI_NMOS
    // Closed before the FIFOs stop, so that no controller's request waits for them.
    ff_dektec_nmos_close(&context->nmos);
#endif

    for (int i = 0; i < s->nb_streams; i++) {
        result = AvFifo_TxFifo_Stop(context->fifos[i]);
        if (result != DTAPI_OK) {
            const char *message = ff_dektec_avfifo_result_to_string(result);
            av_log(s, AV_LOG_ERROR, "Error stopping TxFifo: %s\n", message);
            return -1;
        }
        AvFifo_TxFifo_Freep(&context->fifos[i]);
    }
    av_freep(&context->fifos);

    return 1;
}

static int ff_dektec_write_header(AVFormatContext *s)
{
    DekTecMuxContext* context = (DekTecMuxContext*)s->priv_data;
    unsigned int result = 0;
    int ret = 0;
    int n_hw_funcs = 0;
    DtHwFuncDesc *hw_funcs = NULL;
    int valid_serial_number = 0;

    ret = ff_dektec_parse_device(s, s->url, &context->serial_number, &context->port);
    if (ret < 0)
        return ret;

    ret = ff_get_hw_funcs(&hw_funcs, &n_hw_funcs);
    if (ret < 0) {
        av_log(s, AV_LOG_ERROR, "Error listing hardware functions\n");
        return ret;
    }

    for (int i = 0; i < n_hw_funcs; i++) {
        if (hw_funcs[i].SerialNumber == context->serial_number) {
            valid_serial_number = 1;
            if (hw_funcs[i].IsAvFifo) {
                context->write_header = avfifo_write_header;
                context->write_packet = avfifo_write_packet;
                context->write_trailer = avfifo_write_trailer;
            } else {
                context->write_header = outpchannel_write_header;
                context->write_packet = outpchannel_write_packet;
                context->write_trailer = outpchannel_write_trailer;
            }
            break;
        }
    }
    av_freep(&hw_funcs);
    if (!valid_serial_number) {
        av_log(s, AV_LOG_ERROR,
               "Unsupported device with serial number %" PRId64 "\n",
               context->serial_number);
        return -1;
    }

    context->device = DtDevice_Alloc();
    if (!context->device) {
        av_log(s, AV_LOG_ERROR, "Could not allocate DtDevice\n");
        return -1;
    }

    result = DtDevice_AttachToSerial(context->device, context->serial_number);
    if (result != DTAPI_OK) {
        av_log(s, AV_LOG_ERROR, "Could not attach to %"PRId64"\n", context->serial_number);
        return -1;
    }

    return context->write_header(s);
}

static int ff_dektec_write_packet(AVFormatContext *s, AVPacket *pkt)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    return context->write_packet(s, pkt);
}

static int ff_dektec_write_trailer(AVFormatContext *s)
{
    DekTecMuxContext *context = (DekTecMuxContext *)s->priv_data;
    return context->write_trailer(s);
}

/* A sender that the trailer did not stop, after an error, is stopped here. */
static void ff_dektec_deinit(AVFormatContext *s)
{
    stop_sender(s);
}

static int ff_dektec_list_output_devices(AVFormatContext *s, struct AVDeviceInfoList *device_list)
{
    return ff_dektec_list_devices(device_list, 1);
}

static const AVClass dektec_muxer_class = {
    .class_name = "DekTec outdev",
    .item_name  = av_default_item_name,
    .option     = options,
    .version    = LIBAVUTIL_VERSION_INT,
    .category   = AV_CLASS_CATEGORY_DEVICE_VIDEO_OUTPUT,
};

const FFOutputFormat ff_dektec_muxer = {
    .p.name           = "dektec",
    .p.long_name      = NULL_IF_CONFIG_SMALL("DekTec output"),
    .p.audio_codec    = AV_CODEC_ID_PCM_S24BE,
    .p.video_codec    = AV_CODEC_ID_WRAPPED_AVFRAME,
    .p.subtitle_codec = AV_CODEC_ID_NONE,
    .p.flags          = AVFMT_NOFILE,
    .p.priv_class     = &dektec_muxer_class,
    .priv_data_size   = sizeof(DekTecMuxContext),
    .write_header     = ff_dektec_write_header,
    .write_packet     = ff_dektec_write_packet,
    .write_trailer    = ff_dektec_write_trailer,
    .deinit           = ff_dektec_deinit,
    .get_device_list  = ff_dektec_list_output_devices,
};
