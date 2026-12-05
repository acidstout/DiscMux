/* Disc scan for the GUI: title and track lists of a Blu-ray or DVD in one
   structure, and saving by that structure.
   SPDX-License-Identifier: GPL-3.0-or-later */
#include "bd_disc.h"
#include "dvd_disc.h"

#include <stdlib.h>
#include <string.h>
#include <windows.h>

/* ---- Blu-ray -------------------------------------------------------------- */

static void bd_track(dm_track *t, dm_track_kind kind, const BLURAY_STREAM_INFO *s)
{
    memset(t, 0, sizeof *t);
    t->kind = kind;
    snprintf(t->codec, sizeof t->codec, "%s", bd_codec_name(s->coding_type));
    if (s->lang[0] && s->lang[0] != ' ') snprintf(t->lang, sizeof t->lang, "%.3s", (const char *)s->lang);
    if (kind == TRK_VIDEO) {
        snprintf(t->detail, sizeof t->detail, "%s", bd_video_format(s->format));
    } else if (kind == TRK_AUDIO) {
        const char *d = "";
        switch (s->format) {
        case BLURAY_AUDIO_FORMAT_MONO:       d = "Mono"; break;
        case BLURAY_AUDIO_FORMAT_STEREO:     d = "Stereo"; break;
        case BLURAY_AUDIO_FORMAT_MULTI_CHAN: d = L("Mehrkanal", "multichannel"); break;
        case BLURAY_AUDIO_FORMAT_COMBO:      d = L("Stereo + Mehrkanal", "stereo + multichannel"); break;
        }
        snprintf(t->detail, sizeof t->detail, "%s", d);
    }
}

static void bd_protection(const BLURAY_DISC_INFO *di, char *buf, size_t sz)
{
    int n = 0;
    if (!di->aacs_detected) n = snprintf(buf, sz, "%s", L("AACS: keins", "AACS: none"));
    else if (!di->libaacs_detected) n = snprintf(buf, sz, "%s", L("AACS: libaacs.dll fehlt", "AACS: libaacs.dll missing"));
    else if (di->aacs_handled) n = snprintf(buf, sz, "%s", L("AACS: entschlüsselt", "AACS: decrypted"));
    else n = snprintf(buf, sz, "AACS: %s", bd_aacs_error(di->aacs_error_code));
    if (n < 0 || (size_t)n >= sz || !di->bdplus_detected) return;
    snprintf(buf + n, sz - (size_t)n, ", BD+: %s",
             !di->libbdplus_detected ? L("libbdplus.dll fehlt", "libbdplus.dll missing")
             : di->bdplus_handled    ? L("behandelt", "handled")
                                     : L("nicht behandelt", "not handled"));
}

static int scan_bd(bd_disc *d, dm_disc *out)
{
    const BLURAY_DISC_INFO *di = d->di;
    const char *name = di->disc_name && di->disc_name[0] ? di->disc_name : di->udf_volume_id;
    if (name) snprintf(out->name, sizeof out->name, "%s", name);
    bd_protection(di, out->protection, sizeof out->protection);
    out->locked = d->locked;
    out->main_title = bd_disc_find(d, 0, -1);

    out->titles = calloc(d->n ? d->n : 1, sizeof *out->titles);
    if (!out->titles) return 1;
    for (unsigned i = 0; i < d->n; i++) {
        const BLURAY_TITLE_INFO *ti = d->t[i].ti;
        dm_title *t = &out->titles[out->ntitles++];
        t->no = (int)i + 1;
        t->playlist = (int)ti->playlist;
        t->seconds = (unsigned)(ti->duration / 90000);
        t->chapters = ti->chapter_count;
        t->angles = ti->angle_count;
        for (uint32_t c = 0; c < ti->clip_count; c++) t->bytes += (uint64_t)ti->clips[c].pkt_count * 192;
        if (!ti->clip_count) continue;

        /* tracks of the first clip, in the order bd_save maps them */
        const BLURAY_CLIP_INFO *c = &ti->clips[0];
        int n = c->video_stream_count + c->audio_stream_count + c->pg_stream_count;
        t->trk = calloc(n ? (size_t)n : 1, sizeof *t->trk);
        if (!t->trk) return 1;
        for (int k = 0; k < c->video_stream_count; k++) bd_track(&t->trk[t->ntrk++], TRK_VIDEO, &c->video_streams[k]);
        for (int k = 0; k < c->audio_stream_count; k++) bd_track(&t->trk[t->ntrk++], TRK_AUDIO, &c->audio_streams[k]);
        for (int k = 0; k < c->pg_stream_count; k++)    bd_track(&t->trk[t->ntrk++], TRK_SUB, &c->pg_streams[k]);
        if (c->video_stream_count)
            snprintf(t->video, sizeof t->video, "%s %s", t->trk[0].codec, t->trk[0].detail);
    }
    return 0;
}

/* ---- DVD ------------------------------------------------------------------ */

/* bytes of the cells of all program chains of a title (all angles) */
static uint64_t dvd_title_bytes(const ifo_handle_t *vts, const ttu_t *ttu)
{
    uint64_t sectors = 0;
    for (unsigned p = 0; p < ttu->nr_of_ptts; p++) {
        unsigned pgcn = ttu->ptt[p].pgcn;
        if (!dvd_pgc_first_use(ttu, p) || pgcn > vts->vts_pgcit->nr_of_pgci_srp) continue;
        const pgc_t *pgc = vts->vts_pgcit->pgci_srp[pgcn - 1].pgc;
        if (!pgc || !pgc->cell_playback) continue;
        for (unsigned c = 0; c < pgc->nr_of_cells; c++)
            if (pgc->cell_playback[c].last_sector >= pgc->cell_playback[c].first_sector)
                sectors += pgc->cell_playback[c].last_sector - pgc->cell_playback[c].first_sector + 1;
    }
    return sectors * DVD_VIDEO_LB_LEN;
}

static int scan_dvd(const char *path, dm_disc *out)
{
    dvd_log_state st = { 0 };
    int rc = 1;
    dvd_reader_t *dvd = dvd_open_logged(path, &st);
    if (!dvd) {
        dm_log(L("Keine lesbare DVD: %s\n", "No readable DVD: %s\n"), path);
        return 1;
    }
    ifo_handle_t *vmg = ifoOpen(dvd, 0);
    ifo_handle_t *vts_cache[100] = { 0 };
    if (!vmg || !vmg->tt_srpt) {
        dm_log(L("VIDEO_TS.IFO nicht lesbar: %s\n", "VIDEO_TS.IFO not readable: %s\n"), path);
        goto done;
    }
    out->kind = SRC_DVD;

    char volid[33] = "";
    unsigned char setid[128];
    if (DVDUDFVolumeInfo(dvd, volid, sizeof volid, setid, sizeof setid) == 0)
        snprintf(out->name, sizeof out->name, "%s", volid);

    const tt_srpt_t *tt = vmg->tt_srpt;
    int read_ok = 0;
    int scr = tt->nr_of_srpts ? dvd_count_scrambled(dvd, tt->title[0].title_set_nr, &read_ok) : 0;
    if (!read_ok) snprintf(out->protection, sizeof out->protection, "%s",
                           L("CSS: unbekannt (nicht lesbar)", "CSS: unknown (not readable)"));
    else if (scr) {
        snprintf(out->protection, sizeof out->protection, "CSS: %s",
                 st.css_missing ? L("libdvdcss-2.dll fehlt", "libdvdcss-2.dll missing")
                                : L("nicht entschlüsselt", "not decrypted"));
        out->locked = 1;
    } else if (st.css_loaded)
        snprintf(out->protection, sizeof out->protection, "%s", L("CSS: lesbar (libdvdcss)", "CSS: readable (libdvdcss)"));
    else
        snprintf(out->protection, sizeof out->protection, "%s", L("CSS: keins", "CSS: none"));

    out->titles = calloc(tt->nr_of_srpts ? tt->nr_of_srpts : 1, sizeof *out->titles);
    if (!out->titles) goto done;
    unsigned best_secs = 0;

    for (unsigned i = 0; i < tt->nr_of_srpts; i++) {
        const title_info_t *ti = &tt->title[i];
        unsigned ts = ti->title_set_nr;
        if (ts == 0 || ts > 99) continue;
        if (!vts_cache[ts]) vts_cache[ts] = ifoOpen(dvd, (int)ts);
        ifo_handle_t *vts = vts_cache[ts];
        if (!vts || !vts->vts_ptt_srpt || !vts->vts_pgcit) continue;
        if (ti->vts_ttn == 0 || ti->vts_ttn > vts->vts_ptt_srpt->nr_of_srpts) continue;
        const ttu_t *ttu = &vts->vts_ptt_srpt->title[ti->vts_ttn - 1];

        const pgc_t *first = NULL;
        unsigned secs = dvd_title_seconds(vts, ttu, &first);
        if ((int)secs < out->min_seconds || !first) continue;

        dm_title *t = &out->titles[out->ntitles];
        t->no = (int)i + 1;
        t->playlist = -1;
        t->seconds = secs;
        t->chapters = ti->nr_of_ptts;
        t->angles = ti->nr_of_angles;
        t->bytes = dvd_title_bytes(vts, ttu);

        dvd_trk_ref list[DVD_MAX_TRK];
        int n = dvd_track_list(vts, first, list);
        t->trk = calloc((size_t)n, sizeof *t->trk);
        if (!t->trk) goto done;
        for (int k = 0; k < n; k++) dvd_track_describe(vts, &list[k], &t->trk[k]);
        t->ntrk = n;
        snprintf(t->video, sizeof t->video, "%s %s", t->trk[0].codec, t->trk[0].detail);

        if (secs > best_secs) { best_secs = secs; out->main_title = out->ntitles; }
        out->ntitles++;
    }
    rc = 0;

done:
    for (int k = 0; k < 100; k++) if (vts_cache[k]) ifoClose(vts_cache[k]);
    if (vmg) ifoClose(vmg);
    DVDClose(dvd);
    return rc;
}

/* ---- API ------------------------------------------------------------------ */

static void name_from_volume(dm_disc *out);

int dm_scan(const char *path, int min_seconds, dm_disc *out)
{
    memset(out, 0, sizeof *out);
    out->main_title = -1;
    out->min_seconds = min_seconds;

    source_kind k = detect_source(path, out->path, sizeof out->path);
    if (k == SRC_NONE) {
        dm_log(L("Keine DVD oder Blu-ray gefunden: %s\n", "No DVD or Blu-ray found: %s\n"), path);
        return 1;
    }
    if (k == SRC_BLURAY || k == SRC_IMAGE) {
        bd_disc d;
        int r = bd_disc_open(&d, out->path, min_seconds, 0);
        if (r == 0) {
            out->kind = SRC_BLURAY;
            r = scan_bd(&d, out);
            bd_disc_close(&d);
            name_from_volume(out);
            if (r) dm_free(out);
            return r;
        }
        if (r > 0 || k == SRC_BLURAY) {
            dm_log(L("libbluray konnte die Blu-ray nicht öffnen: %s\n",
                     "libbluray could not open the Blu-ray: %s\n"), out->path);
            return 1;
        }
    }
    int r = scan_dvd(out->path, out);
    if (!r) name_from_volume(out);
    if (r) dm_free(out);
    return r;
}

/* libbluray reports no UDF volume name for a drive path: use the volume label */
static void name_from_volume(dm_disc *out)
{
    if (out->name[0] || !out->path[0] || out->path[1] != ':') return;
    wchar_t root[4] = { (wchar_t)(unsigned char)out->path[0], L':', L'\\', 0 }, vol[MAX_PATH + 1];
    if (GetVolumeInformationW(root, vol, MAX_PATH + 1, NULL, NULL, NULL, NULL, 0) && vol[0])
        WideCharToMultiByte(CP_UTF8, 0, vol, -1, out->name, (int)sizeof out->name, NULL, NULL);
}

void dm_free(dm_disc *d)
{
    for (int i = 0; i < d->ntitles; i++) free(d->titles[i].trk);
    free(d->titles);
    d->titles = NULL;
    d->ntitles = 0;
}

int dm_save(const dm_disc *d, int title_no, const dm_tracks *tracks, const char *out)
{
    if (d->kind == SRC_BLURAY) {
        int r = bd_save(d->path, out, title_no, -1, d->min_seconds, tracks, 0);
        if (r < 0) dm_log(L("libbluray konnte die Blu-ray nicht öffnen: %s\n",
                            "libbluray could not open the Blu-ray: %s\n"), d->path);
        return r < 0 ? 1 : r;
    }
    if (d->kind == SRC_DVD) return dvd_save(d->path, out, title_no, d->min_seconds, tracks, 0);
    return 1;
}
