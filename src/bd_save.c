/* Blu-ray title -> MKV.
   libbluray delivers the decrypted M2TS stream of a playlist; ffmpeg demuxes
   it (mpegts) and writes Matroska with stream copy. Only Blu-ray LPCM is
   converted (losslessly) to plain PCM, which Matroska can carry.
   SPDX-License-Identifier: GPL-3.0-or-later */
#include "bd_disc.h"
#include "mux.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avstring.h>
#include <libavutil/mathematics.h>

#define IO_BUF (6144 * 32)

/* ---- input: libbluray as an AVIOContext -------------------------------- */

#define UNIT 6144   /* AACS aligned unit: 32 source packets */

typedef struct {
    BLURAY  *bd;
    uint64_t bytes, total;
    int      read_error;
    uint64_t skipped;      /* bytes (dm_skip_errors) */
    unsigned fails;        /* consecutive failed units */
    unsigned logged;
    /* ffmpeg's packet positions count delivered bytes only; after a skip
       they lag behind the title position. Each skip is a breakpoint:
       from delivered byte `at` on, add `add`. */
    uint64_t delivered;
    struct skip_bp { uint64_t at, add; } *bp;
    unsigned nbp, cap;
    unsigned bp_cur;       /* breakpoints [0, bp_cur) are at or before the last position */
} bd_io;

/* title byte position of a demuxer packet position; positions nearly always
   grow, so the search starts where the previous one ended */
static int64_t title_pos(bd_io *c, int64_t pos)
{
    if (pos < 0 || !c->nbp) return pos;
    while (c->bp_cur < c->nbp && (uint64_t)pos >= c->bp[c->bp_cur].at) c->bp_cur++;
    while (c->bp_cur > 0 && (uint64_t)pos < c->bp[c->bp_cur - 1].at) c->bp_cur--;
    return pos + (int64_t)(c->bp_cur ? c->bp[c->bp_cur - 1].add : 0);
}

#ifdef DM_FAULT
/* test builds only: DM_FAULT_BD=first-last (MB) makes that range unreadable */
static int bd_read_raw(BLURAY *bd, uint8_t *buf, int size)
{
    static double a = -1, b = -1;
    static int init;
    if (!init) {
        const char *e = getenv("DM_FAULT_BD");
        init = 1;
        if (e && sscanf(e, "%lf-%lf", &a, &b) != 2) a = b = -1;
    }
    double mb = (double)bd_tell(bd) / 1048576.0;
    if (a >= 0 && mb >= a && mb < b) return -1;
    return bd_read(bd, buf, size);
}
#else
#define bd_read_raw bd_read
#endif

static void log_skip(bd_io *c, uint64_t at, uint64_t len)
{
    c->skipped += len;
    if (c->nbp == c->cap) {
        unsigned cap = c->cap ? c->cap * 2 : 64;
        struct skip_bp *nb = realloc(c->bp, cap * sizeof *nb);
        if (nb) { c->bp = nb; c->cap = cap; }
    }
    if (c->nbp < c->cap) c->bp[c->nbp++] = (struct skip_bp){ c->delivered, c->skipped };
    if (++c->logged <= 20)
        dm_log(L("\nDefekter Block bei %.2f GB übersprungen (%u Byte)\n",
                 "\nBad block at %.2f GB skipped (%u bytes)\n"), (double)at / 1e9, (unsigned)len);
    else if (c->logged == 21)
        dm_log("%s", L("\nWeitere defekte Blöcke werden nur noch am Ende gezählt.\n",
                      "\nFurther bad blocks are only counted at the end.\n"));
}

/* libbluray may report a bad aligned unit in two ways: bd_read() returns -1,
   or it skips the unit itself and queues BD_EVENT_READ_ERROR. Both are
   handled: without dm_skip_errors either one aborts the save. */
static int io_read(void *opaque, uint8_t *buf, int size)
{
    bd_io *c = opaque;
    if (c->read_error) return AVERROR(EIO);   /* ffmpeg retries: stay failed */
    for (;;) {
        /* failing reads take long and yield no packets: check Cancel here */
        if (dm_cancel) { c->read_error = 1; return AVERROR_EXIT; }
        uint64_t p0 = bd_tell(c->bd);
        int n = bd_read_raw(c->bd, buf, size);

        unsigned ev_err = 0;
        BD_EVENT ev;
        while (bd_get_event(c->bd, &ev))
            if (ev.event == BD_EVENT_READ_ERROR) ev_err++;

        if (n > 0) {
            if (ev_err) {
                if (!dm_skip_errors) {
                    c->read_error = 1;
                    return AVERROR(EIO);
                }
                log_skip(c, p0, (uint64_t)ev_err * UNIT);
            }
            c->bytes += (uint64_t)n;
            c->delivered += (uint64_t)n;
            c->fails = 0;
            return n;
        }
        if (n == 0) return AVERROR_EOF;
        if (!dm_skip_errors) { c->read_error = 1; return AVERROR(EIO); }

        /* Continue behind the bad unit. bd_seek() lands on the clip's entry
           point (I-frame) at or before the target, so step further ahead
           until it lands past p0; the demuxer resumes cleanly there. */
        if (++c->fails > 1000) {   /* the drive or disc is gone */
            c->read_error = 1;
            return AVERROR(EIO);
        }
        uint64_t p1 = p0;
        for (uint64_t step = UNIT; p1 <= p0; step *= 2) {
            uint64_t next = (p0 / UNIT + 1) * UNIT + step - UNIT;
            if (next >= c->total) {   /* damage up to the end: the tail is lost */
                if (c->total > p0) log_skip(c, p0, c->total - p0);
                return AVERROR_EOF;
            }
            bd_seek(c->bd, next);
            p1 = bd_tell(c->bd);
        }
        log_skip(c, p0, p1 - p0);
        c->bytes += p1 - p0;
    }
}

/* ---- timestamps --------------------------------------------------------- */

/* Each clip of a playlist has its own timestamp base. A packet belongs to
   the clip whose byte range contains its stream position; its playlist time
   is ts - clip.in_time + clip.start_time. The difference is taken modulo
   2^33 because MPEG-TS timestamps wrap (and ffmpeg may have unwrapped). */
typedef struct {
    const BLURAY_TITLE_INFO *ti;
    uint64_t                *clip_end;   /* byte offset where clip i ends */
    unsigned                 cur;
} clip_map;

static unsigned clip_for_pos(clip_map *m, int64_t pos)
{
    if (pos < 0) return m->cur;
    while (m->cur + 1 < m->ti->clip_count && (uint64_t)pos >= m->clip_end[m->cur]) m->cur++;
    /* positions never go backwards by more than the demuxer's buffering,
       but be correct anyway */
    while (m->cur > 0 && (uint64_t)pos < m->clip_end[m->cur - 1]) m->cur--;
    return m->cur;
}

static int64_t to_playlist_time(int64_t ts90, const BLURAY_CLIP_INFO *c)
{
    if (ts90 == AV_NOPTS_VALUE) return ts90;
    const int64_t wrap = INT64_C(1) << 33;
    int64_t d = (ts90 - (int64_t)c->in_time) % wrap;
    if (d < 0) d += wrap;
    if (d >= wrap / 2) d -= wrap;            /* slightly before in_time */
    return d + (int64_t)c->start_time;
}

/* ---- naming ------------------------------------------------------------- */

static void set_lang(AVStream *st, const BLURAY_STREAM_INFO *s)
{
    char lang[4];
    memcpy(lang, s->lang, 3);
    lang[3] = 0;
    if (lang[0] && lang[0] != ' ') av_dict_set(&st->metadata, "language", lang, 0);
}

/* ---- main --------------------------------------------------------------- */

/* Adds output streams for the libbluray stream list of one kind, in disc
   order. ffmpeg's mpegts demuxer sets AVStream.id to the PID. */
static int map_kind(AVFormatContext *ifmt, AVFormatContext *ofmt, stream_map *map,
                    const BLURAY_STREAM_INFO *s, int n, int *first_audio, int verbose,
                    const dm_tracks *tracks, int base)
{
    for (int i = 0; i < n; i++) {
        int found = 0;
        /* deselected tracks stay unmapped and their packets are dropped;
           video (base 0) is always written */
        if (base + i > 0 && !dm_keep(tracks, base + i)) continue;
        for (unsigned k = 0; k < ifmt->nb_streams; k++) {
            AVStream *ist = ifmt->streams[k];
            const AVCodecParameters *par = ist->codecpar;
            if (ist->id != s[i].pid || map[k].out >= 0) continue;
            /* HDMV TrueHD carries an AC3 core on the same PID; ffmpeg exposes it
               as a second stream. Keep only the TrueHD one. */
            if (s[i].coding_type == BLURAY_STREAM_TYPE_AUDIO_TRUHD && par->codec_id != AV_CODEC_ID_TRUEHD)
                continue;
            found = 1;

            if (par->codec_type == AVMEDIA_TYPE_AUDIO &&
                (par->sample_rate == 0 || par->ch_layout.nb_channels == 0)) {
                dm_log(L("  Spur PID 0x%04x (%s) übersprungen: Parameter unbekannt\n",
                         "  Track PID 0x%04x (%s) skipped: unknown parameters\n"),
                       s[i].pid, bd_codec_name(s[i].coding_type));
                break;
            }
            if (par->codec_type == AVMEDIA_TYPE_VIDEO && par->width == 0) {
                dm_log(L("  Videospur PID 0x%04x ohne Auflösung\n",
                         "  Video track PID 0x%04x without resolution\n"), s[i].pid);
                return -1;
            }

            AVStream *ost = avformat_new_stream(ofmt, NULL);
            if (!ost) return -1;
            map[k].out = ost->index;

            if (is_disc_pcm(par->codec_id)) {
                if (pcm_open(&map[k], par, ost) < 0) {
                    dm_log(L("  LPCM-Umwandlung für PID 0x%04x fehlgeschlagen\n",
                             "  LPCM conversion for PID 0x%04x failed\n"), s[i].pid);
                    return -1;
                }
            } else {
                if (avcodec_parameters_copy(ost->codecpar, par) < 0) return -1;
                ost->codecpar->codec_tag = 0;
            }
            ost->time_base = TS90;
            set_lang(ost, &s[i]);

            if (par->codec_type == AVMEDIA_TYPE_AUDIO) {
                char title[64];
                const char *ch = channel_desc(par->ch_layout.nb_channels);
                if (ch) snprintf(title, sizeof title, "%s %s", bd_codec_name(s[i].coding_type), ch);
                else snprintf(title, sizeof title, "%s %dch", bd_codec_name(s[i].coding_type),
                              par->ch_layout.nb_channels);
                av_dict_set(&ost->metadata, "title", title, 0);
                ost->disposition = *first_audio ? AV_DISPOSITION_DEFAULT : 0;
                *first_audio = 0;
            } else if (par->codec_type == AVMEDIA_TYPE_VIDEO) {
                ost->disposition = AV_DISPOSITION_DEFAULT;
            } else {
                ost->disposition = 0;
            }

            if (verbose)
                dm_log(L("  Spur %d: PID 0x%04x %-11s %s\n", "  Track %d: PID 0x%04x %-11s %s\n"),
                       ost->index, s[i].pid, bd_codec_name(s[i].coding_type), lang_or_dash((const char *)s[i].lang));
            break;
        }
        if (!found)
            dm_log(L("  Spur PID 0x%04x (%s) nicht im Datenstrom gefunden\n",
                     "  Track PID 0x%04x (%s) not found in the stream\n"),
                   s[i].pid, bd_codec_name(s[i].coding_type));
    }
    return 0;
}

static int add_chapters(AVFormatContext *ofmt, const BLURAY_TITLE_INFO *ti)
{
    if (ti->chapter_count < 2) return 0;   /* a single mark is no chapter list */
    ofmt->chapters = av_calloc(ti->chapter_count, sizeof *ofmt->chapters);
    if (!ofmt->chapters) return -1;

    for (uint32_t i = 0; i < ti->chapter_count; i++) {
        AVChapter *ch = av_mallocz(sizeof *ch);
        if (!ch) return -1;
        const BLURAY_TITLE_CHAPTER *c = &ti->chapters[i];
        ch->id = (int64_t)i + 1;
        ch->time_base = TS90;
        ch->start = (int64_t)c->start;
        ch->end = i + 1 < ti->chapter_count ? (int64_t)ti->chapters[i + 1].start
                                            : (int64_t)ti->duration;
        char name[64];
        if (c->chapter_name && c->chapter_name[0]) av_strlcpy(name, c->chapter_name, sizeof name);
        else snprintf(name, sizeof name, "Kapitel %02u", i + 1);
        av_dict_set(&ch->metadata, "title", name, 0);
        ofmt->chapters[ofmt->nb_chapters++] = ch;
    }
    return 0;
}

int bd_save(const char *path, const char *out, int title_no, int playlist,
            int min_seconds, const dm_tracks *tracks, int verbose)
{
    int rc = 1;
    bd_disc d;
    AVFormatContext *ifmt = NULL, *ofmt = NULL;
    AVIOContext *avio = NULL;
    stream_map *map = NULL;
    unsigned nmap = 0;
    int created = 0;
    AVPacket *pkt = NULL, *opkt = NULL;
    int64_t *last_dts = NULL;   /* per input stream, TS90 */
    clip_map cm = { 0 };
    bd_io io = { 0 };

    av_log_set_level(verbose ? AV_LOG_WARNING : AV_LOG_ERROR);

    int r = bd_disc_open(&d, path, min_seconds, verbose);
    if (r < 0) return -1;   /* not a Blu-ray: caller may try DVD */
    if (r > 0) return 1;
    if (d.locked) {
        dm_log(L("Disc ist verschlüsselt und nicht lesbar: %s\n",
                 "Disc is encrypted and cannot be read: %s\n"),
               d.di->aacs_detected && !d.di->aacs_handled
                   ? bd_aacs_error(d.di->aacs_error_code) : L("BD+ nicht behandelt", "BD+ not handled"));
        goto done;
    }

    int sel = bd_disc_find(&d, title_no, playlist);
    if (sel < 0) { dm_log(L("Titel nicht gefunden (siehe 'discmux info')\n", "Title not found (see 'discmux info')\n")); goto done; }
    const BLURAY_TITLE_INFO *ti = d.t[sel].ti;
    if (!ti->clip_count) { dm_log(L("Titel hat keine Clips\n", "Title has no clips\n")); goto done; }

    if (!bd_select_title(d.bd, d.t[sel].bd_idx)) { dm_log(L("Titel nicht wählbar\n", "Title cannot be selected\n")); goto done; }
    uint64_t total = bd_get_title_size(d.bd);

    char dur[32];
    fmt_duration(dur, sizeof dur, ti->duration / 90000);
    dm_log(L("Titel %d: %05u.mpls, %s, %u Kapitel, %.2f GB -> %s\n",
             "Title %d: %05u.mpls, %s, %u chapters, %.2f GB -> %s\n"),
           sel + 1, ti->playlist, dur, ti->chapter_count, (double)total / 1e9, out);

    /* byte ranges of the clips inside the title stream */
    cm.ti = ti;
    cm.clip_end = calloc(ti->clip_count, sizeof *cm.clip_end);
    if (!cm.clip_end) goto done;
    for (uint64_t acc = 0, i = 0; i < ti->clip_count; i++) {
        acc += (uint64_t)ti->clips[i].pkt_count * 192;
        cm.clip_end[i] = acc;
    }

    /* ---- open input */
    io.bd = d.bd;
    io.total = total;
    bd_get_event(d.bd, NULL);   /* enables the event queue (BD_EVENT_READ_ERROR) */
    unsigned char *iobuf = av_malloc(IO_BUF);
    if (!iobuf) goto done;
    avio = avio_alloc_context(iobuf, IO_BUF, 0, &io, io_read, NULL, NULL);
    if (!avio) { av_free(iobuf); goto done; }

    ifmt = avformat_alloc_context();
    if (!ifmt) goto done;
    ifmt->pb = avio;
    ifmt->flags |= AVFMT_FLAG_CUSTOM_IO;

    AVDictionary *opt = NULL;
    av_dict_set(&opt, "probesize", "100000000", 0);       /* 100 MB */
    av_dict_set(&opt, "analyzeduration", "30000000", 0);  /* 30 s */
    r = avformat_open_input(&ifmt, NULL, av_find_input_format("mpegts"), &opt);
    av_dict_free(&opt);
    if (r < 0) { dm_log(L("Datenstrom nicht lesbar (%s)\n", "Stream not readable (%s)\n"), av_err2str(r)); goto done; }
    if ((r = avformat_find_stream_info(ifmt, NULL)) < 0) {
        dm_log(L("Spuren nicht erkennbar (%s)\n", "Tracks not recognised (%s)\n"), av_err2str(r));
        goto done;
    }

    /* ---- open output */
    if ((r = avformat_alloc_output_context2(&ofmt, NULL, "matroska", out)) < 0) goto done;
    nmap = ifmt->nb_streams;
    map = calloc(nmap, sizeof *map);
    if (!map) goto done;
    for (unsigned k = 0; k < nmap; k++) map[k].out = -1;

    const BLURAY_CLIP_INFO *c0 = &ti->clips[0];
    int first_audio = 1;
    int nv = c0->video_stream_count, na = c0->audio_stream_count;
    if (map_kind(ifmt, ofmt, map, c0->video_streams, nv, &first_audio, verbose, tracks, 0) < 0 ||
        map_kind(ifmt, ofmt, map, c0->audio_streams, na, &first_audio, verbose, tracks, nv) < 0 ||
        map_kind(ifmt, ofmt, map, c0->pg_streams, c0->pg_stream_count, &first_audio, verbose,
                 tracks, nv + na) < 0)
        goto done;
    if (ofmt->nb_streams == 0) { dm_log(L("Keine Spuren gefunden\n", "No tracks found\n")); goto done; }

    if (add_chapters(ofmt, ti) < 0) goto done;
    const char *name = d.di->disc_name && d.di->disc_name[0] ? d.di->disc_name : d.di->udf_volume_id;
    if (name && name[0]) av_dict_set(&ofmt->metadata, "title", name, 0);
    av_dict_set(&ofmt->metadata, "encoding_tool", "DiscMux " DISCMUX_VERSION, 0);

    if ((r = avio_open(&ofmt->pb, out, AVIO_FLAG_WRITE)) < 0) {
        dm_log(L("Ziel nicht schreibbar: %s (%s)\n", "Cannot write target: %s (%s)\n"), out, av_err2str(r));
        goto done;
    }
    created = 1;
    if ((r = avformat_write_header(ofmt, NULL)) < 0) {
        dm_log(L("MKV-Header fehlgeschlagen (%s)\n", "MKV header failed (%s)\n"), av_err2str(r));
        goto done;
    }

    /* ---- copy */
    pkt = av_packet_alloc();
    opkt = av_packet_alloc();
    if (!pkt || !opkt) goto done;
    ULONGLONG t0 = GetTickCount64();
    uint64_t npk = 0, dropped = 0;
    last_dts = malloc(nmap * sizeof *last_dts);
    if (!last_dts) goto done;
    for (unsigned k = 0; k < nmap; k++) last_dts[k] = AV_NOPTS_VALUE;

    while ((r = av_read_frame(ifmt, pkt)) >= 0) {
        if (dm_cancel) { dm_log(L("\nAbgebrochen\n", "\nCancelled\n")); goto done; }
        /* streams that appear mid-title are not in the map: drop them */
        if (pkt->stream_index >= (int)nmap || map[pkt->stream_index].out < 0) {
            av_packet_unref(pkt);
            continue;
        }
        stream_map *sm = &map[pkt->stream_index];

        AVStream *ist = ifmt->streams[pkt->stream_index];
        const BLURAY_CLIP_INFO *clip = &ti->clips[clip_for_pos(&cm, title_pos(&io, pkt->pos))];
        av_packet_rescale_ts(pkt, ist->time_base, TS90);
        pkt->pts = to_playlist_time(pkt->pts, clip);
        pkt->dts = to_playlist_time(pkt->dts, clip);
        pkt->pos = -1;

        /* around skipped blocks the demuxer can emit stale or torn packets
           whose time goes backwards; Matroska refuses those */
        int64_t *ld = &last_dts[pkt->stream_index];
        if (pkt->dts != AV_NOPTS_VALUE) {
            if (*ld != AV_NOPTS_VALUE && pkt->dts < *ld) {
                av_packet_unref(pkt);
                dropped++;
                continue;
            }
            *ld = pkt->dts;
        }

        if (sm->dec) {
            r = pcm_write(sm, pkt, ofmt, opkt);
            av_packet_unref(pkt);
        } else {
            AVStream *ost = ofmt->streams[sm->out];
            av_packet_rescale_ts(pkt, TS90, ost->time_base);
            pkt->stream_index = sm->out;
            r = av_interleaved_write_frame(ofmt, pkt);
        }
        if (r < 0) { dm_log(L("\nSchreibfehler (%s)\n", "\nWrite error (%s)\n"), av_err2str(r)); goto done; }
        npk++;
        progress(io.bytes, total, t0, 0);
    }
    progress(io.bytes, total, t0, 1);

    if (dm_cancel) { dm_log(L("\nAbgebrochen\n", "\nCancelled\n")); goto done; }
    if (io.read_error) {
        dm_log(L("Lesefehler bei %.2f GB – Disc verschmutzt oder beschädigt? %s\n",
                 "Read error at %.2f GB – disc dirty or damaged? %s\n"),
               (double)io.bytes / 1e9,
               dm_skip_errors ? "" : L("Defekte Sektoren lassen sich überspringen: Option „Defekte Sektoren überspringen“ bzw. --skip-errors", "Bad sectors can be skipped: option “Skip bad sectors” or --skip-errors"));
        goto done;
    }

    for (unsigned k = 0; k < nmap; k++)
        if (map[k].dec && pcm_write(&map[k], NULL, ofmt, opkt) < 0) goto done;

    if ((r = av_write_trailer(ofmt)) < 0) {
        dm_log(L("MKV-Abschluss fehlgeschlagen (%s)\n", "Finishing the MKV failed (%s)\n"), av_err2str(r));
        goto done;
    }
    if (dropped)
        dm_log(L("  %" PRIu64 " Pakete mit rückläufiger Zeit verworfen\n",
                 "  %" PRIu64 " packets with backward time dropped\n"), dropped);
    if (io.skipped)
        dm_log(L("Achtung: %.1f MB defekte Blöcke übersprungen – an diesen Stellen hat die Datei Bild-/Tonfehler.\n",
                 "Warning: %.1f MB of bad blocks skipped – the file has picture/sound glitches there.\n"),
               (double)io.skipped / 1048576.0);
    dm_log(L("Fertig: %" PRIu64 " Pakete, %u Spuren, %u Kapitel\n",
             "Done: %" PRIu64 " packets, %u tracks, %u chapters\n"),
           npk, ofmt->nb_streams, ofmt->nb_chapters);
    rc = 0;

done:
    for (unsigned k = 0; k < nmap; k++) {
        stream_map_free(&map[k]);
    }
    free(map);
    free(last_dts);
    free(io.bp);
    av_packet_free(&pkt);
    av_packet_free(&opkt);
    if (ofmt) {
        if (ofmt->pb) avio_closep(&ofmt->pb);
        avformat_free_context(ofmt);
    }
    if (rc && created) {
        remove_utf8(out);   /* no half-written MKV left behind */
        dm_log(L("Unvollständige Datei gelöscht: %s\n", "Incomplete file deleted: %s\n"), out);
    }
    avformat_close_input(&ifmt);
    if (avio) { av_freep(&avio->buffer); avio_context_free(&avio); }
    free(cm.clip_end);
    bd_disc_close(&d);
    return rc;
}
