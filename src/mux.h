/* Helpers shared by the Blu-ray and DVD writers.
   SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DISCMUX_MUX_H
#define DISCMUX_MUX_H

#include "discmux.h"

#include <windows.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>

#define TS90 ((AVRational){ 1, 90000 })

/* Disc PCM (Blu-ray LPCM, DVD LPCM) has no Matroska codec id; it is decoded
   and written again as plain little-endian PCM, which is lossless. */
typedef struct {
    int             out;        /* output stream index, -1 = dropped */
    AVCodecContext *dec, *enc;  /* only for PCM conversion */
    AVFrame        *frame;
} stream_map;

const char *channel_desc(int channels);   /* "Stereo", "5.1", ... or NULL */
int  is_disc_pcm(enum AVCodecID id);
int  pcm_open(stream_map *sm, const AVCodecParameters *par, AVStream *ost);
/* pkt: timestamps in 1/90000; NULL flushes */
int  pcm_write(stream_map *sm, AVPacket *pkt, AVFormatContext *ofmt, AVPacket *opkt);
void stream_map_free(stream_map *sm);

void progress(uint64_t done, uint64_t total, ULONGLONG t0, int final);

#endif
