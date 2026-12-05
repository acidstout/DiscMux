/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "mux.h"

const char *channel_desc(int n)
{
    switch (n) {
    case 1: return "Mono";
    case 2: return "Stereo";
    case 6: return "5.1";
    case 7: return "6.1";
    case 8: return "7.1";
    default: return NULL;
    }
}

int is_disc_pcm(enum AVCodecID id)
{
    return id == AV_CODEC_ID_PCM_BLURAY || id == AV_CODEC_ID_PCM_DVD;
}

void progress(uint64_t done, uint64_t total, ULONGLONG t0, int final)
{
    static ULONGLONG last;
    ULONGLONG now = GetTickCount64();
    if (!final && now - last < 500) return;
    last = now;

    if (total && done > total) total = done;
    double secs = (double)(now - t0) / 1000.0;
    double mbs = secs > 0 ? (double)done / 1048576.0 / secs : 0;
    if (dm_progress_hook) { dm_progress_hook(done, total, mbs, final); return; }
    double pct = total ? 100.0 * (double)done / (double)total : 0;
    char eta[32] = "-";
    if (mbs > 0.1 && total > done)
        fmt_duration(eta, sizeof eta, (uint64_t)((double)(total - done) / 1048576.0 / mbs));

    fprintf(stderr, "\r  %5.1f %%  %6.2f / %.2f GB  %6.1f MB/s  Rest %s   ",
            pct, (double)done / 1e9, (double)total / 1e9, mbs, eta);
    if (final) fputc('\n', stderr);
}

int pcm_open(stream_map *sm, const AVCodecParameters *par, AVStream *ost)
{
    const AVCodec *dc = avcodec_find_decoder(par->codec_id);
    if (!dc) return -1;
    sm->dec = avcodec_alloc_context3(dc);
    if (!sm->dec || avcodec_parameters_to_context(sm->dec, par) < 0) return -1;
    sm->dec->pkt_timebase = TS90;
    if (avcodec_open2(sm->dec, dc, NULL) < 0) return -1;

    int s24 = sm->dec->sample_fmt == AV_SAMPLE_FMT_S32;
    const AVCodec *ec = avcodec_find_encoder(s24 ? AV_CODEC_ID_PCM_S24LE : AV_CODEC_ID_PCM_S16LE);
    sm->enc = avcodec_alloc_context3(ec);
    if (!sm->enc) return -1;
    sm->enc->sample_fmt = sm->dec->sample_fmt;
    sm->enc->sample_rate = sm->dec->sample_rate;
    sm->enc->time_base = TS90;
    if (sm->dec->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC)   /* DVD LPCM carries no layout */
        av_channel_layout_default(&sm->enc->ch_layout, sm->dec->ch_layout.nb_channels);
    else if (av_channel_layout_copy(&sm->enc->ch_layout, &sm->dec->ch_layout) < 0)
        return -1;
    if (s24) sm->enc->bits_per_raw_sample = 24;
    if (avcodec_open2(sm->enc, ec, NULL) < 0) return -1;

    sm->frame = av_frame_alloc();
    if (!sm->frame) return -1;
    return avcodec_parameters_from_context(ost->codecpar, sm->enc);
}

static int drain_enc(stream_map *sm, AVFormatContext *ofmt, AVPacket *opkt)
{
    int r;
    while (avcodec_receive_packet(sm->enc, opkt) >= 0) {
        AVStream *ost = ofmt->streams[sm->out];
        av_packet_rescale_ts(opkt, TS90, ost->time_base);
        opkt->stream_index = sm->out;
        if ((r = av_interleaved_write_frame(ofmt, opkt)) < 0) return r;
    }
    return 0;
}

int pcm_write(stream_map *sm, AVPacket *pkt, AVFormatContext *ofmt, AVPacket *opkt)
{
    int r = avcodec_send_packet(sm->dec, pkt);
    if (r < 0 && r != AVERROR_EOF) return r;
    while ((r = avcodec_receive_frame(sm->dec, sm->frame)) >= 0) {
        r = avcodec_send_frame(sm->enc, sm->frame);
        av_frame_unref(sm->frame);
        if (r < 0) return r;
        if ((r = drain_enc(sm, ofmt, opkt)) < 0) return r;
    }
    if (!pkt) {
        avcodec_send_frame(sm->enc, NULL);
        if ((r = drain_enc(sm, ofmt, opkt)) < 0) return r;
    }
    return (r == AVERROR(EAGAIN) || r == AVERROR_EOF) ? 0 : r;
}

void stream_map_free(stream_map *sm)
{
    avcodec_free_context(&sm->dec);
    avcodec_free_context(&sm->enc);
    av_frame_free(&sm->frame);
}
