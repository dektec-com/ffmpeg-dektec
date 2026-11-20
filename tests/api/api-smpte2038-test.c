/*
 * SMPTE ST 2038 streams for the tests of the sdi format and the dektec device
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
 * @file
 * Writes an MPEG-TS file with an ST 2038 stream of ancillary packets at known lines and
 * places, and lists the ancillary packets of the ST 2038 stream of any input, so that
 * a test can follow them through SDI and back:
 *
 *     api-smpte2038-test write OUT.ts PROFILE RATE_NUM RATE_DEN FRAMES
 *     api-smpte2038-test read IN [FORMAT [OPTION=VALUE]]
 *
 * PROFILE is sd, hd, uhd or levelb; see put_frame(). Each packet's words follow from the
 * frame's number, so that a packet that went with another frame shows.
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libavcodec/codec_id.h"
#include "libavformat/avformat.h"
#include "libavutil/dict.h"
#include "libavutil/mathematics.h"
#include "libavutil/mem.h"
#include "libavutil/timestamp.h"

/* An ancillary packet: its place, its IDs and its user data words. */
typedef struct Anc {
    int chroma;
    int line;
    int offset;
    int did;
    int sdid;
    int nb_words;
    uint16_t words[255];
} Anc;

/* An 8-bit value with its even parity in bit 8 and the inverse in bit 9. */
static unsigned with_parity(unsigned value)
{
    unsigned ones = 0;

    for (int b = 0; b < 8; b++)
        ones += value >> b & 1;
    return (value & 0xFF) | (ones & 1) << 8 | ((ones & 1) ^ 1) << 9;
}

/* The checksum word of the 10-bit words from the DID to the last user data word. */
static unsigned checksum(const unsigned *words, int n)
{
    unsigned sum = 0;

    for (int i = 0; i < n; i++)
        sum += words[i] & 0x1FF;
    sum &= 0x1FF;
    return sum | ((~sum & 0x100) << 1);
}

static void put_bits_at(uint8_t *buf, size_t *pos, unsigned value, int n)
{
    for (int i = n - 1; i >= 0; i--, (*pos)++)
        if (value >> i & 1)
            buf[*pos >> 3] |= 0x80 >> (*pos & 7);
}

static int get_bits_at(const uint8_t *buf, size_t size, size_t *pos, int n)
{
    unsigned value = 0;

    if (*pos + n > size)
        return -1;
    for (int i = 0; i < n; i++, (*pos)++)
        value = value << 1 | (buf[*pos >> 3] >> (7 - (*pos & 7)) & 1);
    return (int)value;
}

/* Fill a with a packet whose words follow from frame. */
static void make_anc(Anc *a, int frame, int chroma, int line, int offset, int did,
                     int sdid, int nb_words)
{
    a->chroma = chroma;
    a->line = line;
    a->offset = offset;
    a->did = did;
    a->sdid = sdid;
    a->nb_words = nb_words;
    for (int i = 0; i < nb_words; i++)
        a->words[i] = with_parity((unsigned)(frame * 16 + did + i) & 0xFF);
}

/* Write the n packets of one line as one packet of the ST 2038 stream. */
static int write_line(AVFormatContext *oc, int64_t pts, const Anc *anc, int n)
{
    AVPacket *pkt = av_packet_alloc();
    size_t size = 0, pos = 0;
    int ret;

    if (!pkt)
        return AVERROR(ENOMEM);
    for (int i = 0; i < n; i++)
        size += (30 + 10 * (anc[i].nb_words + 4) + 7) / 8;
    ret = av_new_packet(pkt, (int)size);
    if (ret < 0)
        goto end;
    memset(pkt->data, 0, size);
    for (int i = 0; i < n; i++) {
        const Anc *a = &anc[i];
        unsigned words[258];
        int k = 0;

        words[k++] = with_parity(a->did);
        words[k++] = with_parity(a->sdid);
        words[k++] = with_parity(a->nb_words);
        for (int w = 0; w < a->nb_words; w++)
            words[k++] = a->words[w];
        put_bits_at(pkt->data, &pos, 0, 6);
        put_bits_at(pkt->data, &pos, a->chroma, 1);
        put_bits_at(pkt->data, &pos, a->line, 11);
        put_bits_at(pkt->data, &pos, a->offset, 12);
        for (int w = 0; w < k; w++)
            put_bits_at(pkt->data, &pos, words[w], 10);
        put_bits_at(pkt->data, &pos, checksum(words, k), 10);
        while (pos & 7)
            put_bits_at(pkt->data, &pos, 1, 1);
    }
    pkt->stream_index = 0;
    pkt->pts = pkt->dts = pts;
    ret = av_write_frame(oc, pkt);
end:
    av_packet_free(&pkt);
    return ret;
}

/*
 * The packets of frame f, line by line:
 *   - in the VANC on the luma, an AFD packet before a caption packet whose place comes
 *     first, which the output puts in the order of the places;
 *   - in HD and up, a packet in the VANC on the chroma;
 *   - in the HANC, a packet at the start of the space past the active part;
 *   - the payload ID, an audio packet and a packet in the VANC of an active line, which
 *     the output leaves out;
 *   - in 2160p, eight packets of 255 words in one VANC, the eighth of which goes on the
 *     second link.
 * In 3G level B both pictures of a frame of the interface take these lines, as CDTAPI
 * numbers the interface's lines.
 */
static int put_frame(AVFormatContext *oc, int64_t pts, const char *profile, int f)
{
    const int sd = !strcmp(profile, "sd"), uhd = !strcmp(profile, "uhd");
    const int hanc = sd ? 1440 + 4 : 1920 + 8;
    Anc *anc = av_calloc(8, sizeof(*anc));
    int ret;

    if (!anc)
        return AVERROR(ENOMEM);
    make_anc(&anc[0], f, 0, 9, 0, 0x41, 0x01, 4);       // payload ID
    ret = write_line(oc, pts, anc, 1);
    make_anc(&anc[0], f, 0, 12, 13, 0x41, 0x05, 4);     // AFD
    make_anc(&anc[1], f, 0, 12, 0, 0x61, 0x01, 6);      // captions
    if (ret >= 0)
        ret = write_line(oc, pts, anc, 2);
    if (ret >= 0 && !sd) {
        make_anc(&anc[0], f, 1, 13, 0, 0x45, 0x01, 3);
        ret = write_line(oc, pts, anc, 1);
    }
    if (ret >= 0 && uhd) {
        for (int i = 0; i < 8; i++)
            make_anc(&anc[i], f, 0, 14, i * 262, 0x50, i, 255);
        ret = write_line(oc, pts, anc, 8);
    }
    if (ret >= 0) {
        make_anc(&anc[0], f, 0, 50, 0, 0x51, 0x01, 2);           // an active line
        ret = write_line(oc, pts, anc, 1);
    }
    make_anc(&anc[0], f, 0, 100, hanc, 0x60, 0x60, 8);   // HANC
    make_anc(&anc[1], f, 1, 100, hanc, 0xE7, 0x01, 24);  // audio
    if (ret >= 0)
        ret = write_line(oc, pts, anc, sd ? 1 : 2);
    av_free(anc);
    return ret;
}

static int write_file(const char *out, const char *profile, int num, int den, int frames)
{
    AVFormatContext *oc = NULL;
    AVStream *st;
    int ret = avformat_alloc_output_context2(&oc, NULL, "mpegts", out);

    if (ret < 0)
        return ret;
    oc->flags |= AVFMT_FLAG_BITEXACT;
    st = avformat_new_stream(oc, NULL);
    if (!st) {
        ret = AVERROR(ENOMEM);
        goto end;
    }
    st->codecpar->codec_type = AVMEDIA_TYPE_DATA;
    st->codecpar->codec_id = AV_CODEC_ID_SMPTE_2038;
    st->time_base = (AVRational){ den, num };
    ret = avio_open(&oc->pb, out, AVIO_FLAG_WRITE);
    if (ret < 0)
        goto end;
    ret = avformat_write_header(oc, NULL);
    for (int f = 0; ret >= 0 && f < frames; f++)
        ret = put_frame(oc, av_rescale_q(f, (AVRational){ den, num }, st->time_base),
                        profile, f);
    if (ret >= 0)
        ret = av_write_trailer(oc);
end:
    if (oc && oc->pb)
        avio_closep(&oc->pb);
    avformat_free_context(oc);
    return ret;
}

/* List the ancillary packets of one packet of an ST 2038 stream. */
static void list_packet(const AVPacket *pkt, const AVStream *st)
{
    size_t size = (size_t)pkt->size * 8, pos = 0;

    while (pos + 60 <= size) {
        unsigned words[258];
        int c, line, offset, n, k = 0, sum;

        if (get_bits_at(pkt->data, size, &pos, 6) != 0)
            break;
        c = get_bits_at(pkt->data, size, &pos, 1);
        line = get_bits_at(pkt->data, size, &pos, 11);
        offset = get_bits_at(pkt->data, size, &pos, 12);
        for (int i = 0; i < 3; i++)
            words[k++] = get_bits_at(pkt->data, size, &pos, 10);
        n = words[2] & 0xFF;
        for (int w = 0; w < n; w++)
            words[k++] = get_bits_at(pkt->data, size, &pos, 10);
        sum = get_bits_at(pkt->data, size, &pos, 10);
        pos = (pos + 7) & ~(size_t)7;
        printf("%s line %4d %c offset %4d %02X/%02X n %3d words", av_ts2timestr(pkt->pts,
               &st->time_base), line, c ? 'C' : 'Y', offset, words[0] & 0xFF,
               words[1] & 0xFF, n);
        for (int w = 3; w < FFMIN(k, 6); w++)
            printf(" %03X", words[w]);
        printf(" checksum %s\n", (unsigned)sum == checksum(words, k) ? "ok" : "BAD");
    }
}

static int read_file(const char *in, const char *format, const char *option)
{
    AVFormatContext *ic = NULL;
    AVDictionary *options = NULL;
    AVPacket *pkt = av_packet_alloc();
    int index = -1, ret;

    if (!pkt)
        return AVERROR(ENOMEM);
    if (option) {
        char *value = strchr(option, '=');

        if (value) {
            *value++ = 0;
            av_dict_set(&options, option, value, 0);
        }
    }
    ret = avformat_open_input(&ic, in, format ? av_find_input_format(format) : NULL,
                              &options);
    av_dict_free(&options);
    if (ret < 0)
        goto end;
    ret = avformat_find_stream_info(ic, NULL);
    if (ret < 0)
        goto end;
    for (int i = 0; i < ic->nb_streams; i++)
        if (ic->streams[i]->codecpar->codec_id == AV_CODEC_ID_SMPTE_2038)
            index = i;
    if (index < 0) {
        fprintf(stderr, "No ST 2038 stream\n");
        ret = AVERROR_STREAM_NOT_FOUND;
        goto end;
    }
    while ((ret = av_read_frame(ic, pkt)) >= 0) {
        if (pkt->stream_index == index)
            list_packet(pkt, ic->streams[index]);
        av_packet_unref(pkt);
    }
    if (ret == AVERROR_EOF)
        ret = 0;
end:
    av_packet_free(&pkt);
    avformat_close_input(&ic);
    return ret;
}

int main(int argc, char **argv)
{
    int ret;

    if (argc >= 7 && !strcmp(argv[1], "write"))
        ret = write_file(argv[2], argv[3], atoi(argv[4]), atoi(argv[5]), atoi(argv[6]));
    else if (argc >= 3 && !strcmp(argv[1], "read"))
        ret = read_file(argv[2], argc > 3 ? argv[3] : NULL, argc > 4 ? argv[4] : NULL);
    else {
        fprintf(stderr, "Usage: %s write OUT.ts PROFILE RATE_NUM RATE_DEN FRAMES\n"
                "       %s read IN [FORMAT [OPTION=VALUE]]\n", argv[0], argv[0]);
        return 2;
    }
    if (ret < 0) {
        fprintf(stderr, "%s\n", av_err2str(ret));
        return 1;
    }
    return 0;
}
