/* Blu-ray: open a disc and build the de-duplicated title list.
   SPDX-License-Identifier: GPL-3.0-or-later */
#include "bd_disc.h"

#include <stdlib.h>
#include <string.h>

#include <libbluray/log_control.h>

/* Two playlists are the same content when they play the same clips over the
   same ranges. Discs often carry the main movie twice, e.g. once with and once
   without chapter marks; libbluray's TITLES_RELEVANT does not catch that. */
static int same_content(const BLURAY_TITLE_INFO *a, const BLURAY_TITLE_INFO *b)
{
    if (a->clip_count != b->clip_count || a->angle_count != b->angle_count) return 0;
    for (uint32_t i = 0; i < a->clip_count; i++) {
        const BLURAY_CLIP_INFO *x = &a->clips[i], *y = &b->clips[i];
        if (memcmp(x->clip_id, y->clip_id, sizeof x->clip_id) ||
            x->in_time != y->in_time || x->out_time != y->out_time) return 0;
    }
    return 1;
}

/* prefer chapters, then the lower playlist number */
static int better(const BLURAY_TITLE_INFO *a, const BLURAY_TITLE_INFO *b)
{
    if (a->chapter_count != b->chapter_count) return a->chapter_count > b->chapter_count;
    return a->playlist < b->playlist;
}

int bd_disc_open(bd_disc *d, const char *path, int min_seconds, int verbose)
{
    memset(d, 0, sizeof *d);

    /* libbluray, libaacs and libbdplus print diagnostics to stderr by default */
    if (!verbose) {
        bd_set_debug_mask(0);
        _putenv("AACS_DEBUG_MASK=0");
        _putenv("BDPLUS_DEBUG_MASK=0");
    }

    d->bd = bd_open(path, NULL);
    if (!d->bd) return -1;

    d->di = bd_get_disc_info(d->bd);
    if (!d->di || !d->di->bluray_detected) { bd_close(d->bd); d->bd = NULL; return -1; }

    d->locked = (d->di->aacs_detected && !d->di->aacs_handled) ||
                (d->di->bdplus_detected && !d->di->bdplus_handled);

    uint32_t n = bd_get_titles(d->bd, TITLES_RELEVANT, (uint32_t)min_seconds);
    d->t = calloc(n ? n : 1, sizeof *d->t);
    if (!d->t) { bd_close(d->bd); d->bd = NULL; return 1; }

    for (uint32_t i = 0; i < n; i++) {
        BLURAY_TITLE_INFO *ti = bd_get_title_info(d->bd, i, 0);
        if (!ti) continue;

        unsigned dup = d->n;
        for (unsigned k = 0; k < d->n; k++)
            if (same_content(d->t[k].ti, ti)) { dup = k; break; }

        if (dup == d->n) {
            d->t[d->n].bd_idx = i;
            d->t[d->n].ti = ti;
            d->n++;
        } else if (better(ti, d->t[dup].ti)) {
            d->t[dup].dup_of_playlist = d->t[dup].ti->playlist;
            bd_free_title_info(d->t[dup].ti);
            d->t[dup].bd_idx = i;
            d->t[dup].ti = ti;
        } else {
            if (!d->t[dup].dup_of_playlist) d->t[dup].dup_of_playlist = ti->playlist;
            bd_free_title_info(ti);
        }
    }
    return 0;
}

void bd_disc_close(bd_disc *d)
{
    for (unsigned i = 0; i < d->n; i++) bd_free_title_info(d->t[i].ti);
    free(d->t);
    if (d->bd) bd_close(d->bd);
    memset(d, 0, sizeof *d);
}

int bd_disc_find(const bd_disc *d, int title_no, int playlist)
{
    if (playlist >= 0) {
        for (unsigned i = 0; i < d->n; i++)
            if ((int)d->t[i].ti->playlist == playlist) return (int)i;
        return -1;
    }
    if (title_no > 0) return title_no <= (int)d->n ? title_no - 1 : -1;

    /* default: the longest title, i.e. normally the main movie */
    int best = -1;
    for (unsigned i = 0; i < d->n; i++)
        if (best < 0 || d->t[i].ti->duration > d->t[best].ti->duration) best = (int)i;
    return best;
}

const char *bd_codec_name(uint8_t t)
{
    switch (t) {
    case BLURAY_STREAM_TYPE_VIDEO_MPEG1:        return "MPEG-1";
    case BLURAY_STREAM_TYPE_VIDEO_MPEG2:        return "MPEG-2";
    case BLURAY_STREAM_TYPE_VIDEO_VC1:          return "VC-1";
    case BLURAY_STREAM_TYPE_VIDEO_H264:         return "H.264";
    case BLURAY_STREAM_TYPE_VIDEO_HEVC:         return "HEVC";
    case BLURAY_STREAM_TYPE_AUDIO_MPEG1:        return "MP1";
    case BLURAY_STREAM_TYPE_AUDIO_MPEG2:        return "MP2";
    case BLURAY_STREAM_TYPE_AUDIO_LPCM:         return "LPCM";
    case BLURAY_STREAM_TYPE_AUDIO_AC3:          return "AC3";
    case BLURAY_STREAM_TYPE_AUDIO_DTS:          return "DTS";
    case BLURAY_STREAM_TYPE_AUDIO_TRUHD:        return "TrueHD";
    case BLURAY_STREAM_TYPE_AUDIO_AC3PLUS:      return "E-AC3";
    case BLURAY_STREAM_TYPE_AUDIO_DTSHD:        return "DTS-HD HRA";
    case BLURAY_STREAM_TYPE_AUDIO_DTSHD_MASTER: return "DTS-HD MA";
    case BLURAY_STREAM_TYPE_AUDIO_AC3PLUS_SECONDARY: return "E-AC3 (2nd)";
    case BLURAY_STREAM_TYPE_AUDIO_DTSHD_SECONDARY:   return "DTS-HD (2nd)";
    case BLURAY_STREAM_TYPE_SUB_PG:             return "PGS";
    case BLURAY_STREAM_TYPE_SUB_IG:             return "IG";
    case BLURAY_STREAM_TYPE_SUB_TEXT:           return "TextST";
    default:                                    return "?";
    }
}

const char *bd_video_format(uint8_t f)
{
    switch (f) {
    case BLURAY_VIDEO_FORMAT_480I:  return "480i";
    case BLURAY_VIDEO_FORMAT_576I:  return "576i";
    case BLURAY_VIDEO_FORMAT_480P:  return "480p";
    case BLURAY_VIDEO_FORMAT_1080I: return "1080i";
    case BLURAY_VIDEO_FORMAT_720P:  return "720p";
    case BLURAY_VIDEO_FORMAT_1080P: return "1080p";
    case BLURAY_VIDEO_FORMAT_576P:  return "576p";
    case BLURAY_VIDEO_FORMAT_2160P: return "2160p";
    default:                        return "";
    }
}

const char *bd_aacs_error(int code)
{
    switch (code) {
    case BD_AACS_CORRUPTED_DISC: return "AACS-Dateien der Disc defekt";
    case BD_AACS_NO_CONFIG:      return "KEYDB.cfg fehlt (%APPDATA%\\aacs\\KEYDB.cfg)";
    case BD_AACS_NO_PK:          return "kein passender Schluessel in KEYDB.cfg";
    case BD_AACS_NO_CERT:        return "kein gueltiges Host-Zertifikat in KEYDB.cfg";
    case BD_AACS_CERT_REVOKED:   return "alle Host-Zertifikate gesperrt";
    case BD_AACS_MMC_FAILED:     return "Laufwerks-Authentifizierung gescheitert";
    default:                     return "unbekannter Fehler";
    }
}
