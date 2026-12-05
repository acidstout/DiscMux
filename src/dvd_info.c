/* DVD: disc status and title list via libdvdread.
   SPDX-License-Identifier: GPL-3.0-or-later */
#include "dvd_disc.h"

#include <stdarg.h>
#include <string.h>

#include <dvdread/version.h>

void dvd_print_lib_versions(void)
{
    printf("libdvdread  %d.%d.%d\n",
           DVDREAD_VERSION_MAJOR, DVDREAD_VERSION_MINOR, DVDREAD_VERSION_MICRO);
}

static void log_cb(void *priv, dvd_logger_level_t lvl, const char *fmt, va_list ap)
{
    dvd_log_state *st = priv;
    char msg[512];
    vsnprintf(msg, sizeof msg, fmt, ap);

    if (strstr(msg, "libdvdcss")) {
        if (strstr(msg, "Using") || strstr(msg, "version")) st->css_loaded = 1;
    }
    if (strstr(msg, "Encrypted DVD support unavailable")) st->css_missing = 1;

    if (st->verbose || lvl == DVD_LOGGER_LEVEL_ERROR)
        dm_log("  [libdvdread] %s\n", msg);
}

dvd_reader_t *dvd_open_logged(const char *path, dvd_log_state *st)
{
    static const dvd_logger_cb cb = { log_cb };
    return DVDOpen2(st, &cb, path);
}

static unsigned bcd(uint8_t v) { return (v >> 4) * 10u + (v & 0x0fu); }

static unsigned pgc_seconds(const pgc_t *pgc)
{
    const dvd_time_t *t = &pgc->playback_time;
    return bcd(t->hour) * 3600u + bcd(t->minute) * 60u + bcd(t->second);
}

static const char *audio_name(unsigned f)
{
    switch (f) {
    case 0: return "AC3";
    case 2: return "MPEG-1";
    case 3: return "MPEG-2";
    case 4: return "LPCM";
    case 6: return "DTS";
    default: return "?";
    }
}

static void lang2(uint16_t code, char out[3])
{
    out[0] = (char)(code >> 8);
    out[1] = (char)(code & 0xff);
    out[2] = 0;
    if (out[0] < 'a' || out[0] > 'z') strcpy(out, "-");
}

int dvd_track_list(const ifo_handle_t *vts, const pgc_t *pgc, dvd_trk_ref out[DVD_MAX_TRK])
{
    const vtsi_mat_t *m = vts->vtsi_mat;
    int n = 0;
    out[n++] = (dvd_trk_ref){ TRK_VIDEO, 0, 0 };
    for (unsigned k = 0; k < 8 && k < m->nr_of_vts_audio_streams; k++)
        if (pgc->audio_control[k] & 0x8000)
            out[n++] = (dvd_trk_ref){ TRK_AUDIO, k, (pgc->audio_control[k] >> 8) & 7u };

    /* the physical stream depends on the display shape; several logical
       streams may point at the same one */
    int wide = m->vts_video_attr.display_aspect_ratio == 3;
    uint32_t used = 0;
    for (unsigned k = 0; k < 32 && k < m->nr_of_vts_subp_streams; k++) {
        uint32_t ctl = pgc->subp_control[k];
        if (!(ctl & 0x80000000u)) continue;
        unsigned phys = wide ? (ctl >> 16) & 0x1f : (ctl >> 24) & 0x1f;
        if (used & (1u << phys)) continue;
        used |= 1u << phys;
        out[n++] = (dvd_trk_ref){ TRK_SUB, k, phys };
    }
    return n;
}

void dvd_track_describe(const ifo_handle_t *vts, const dvd_trk_ref *r, dm_track *t)
{
    const vtsi_mat_t *m = vts->vtsi_mat;
    char l[3];
    memset(t, 0, sizeof *t);
    t->kind = r->kind;
    if (r->kind == TRK_VIDEO) {
        const video_attr_t *v = &m->vts_video_attr;
        snprintf(t->codec, sizeof t->codec, "MPEG-%u", v->mpeg_version + 1u);
        snprintf(t->detail, sizeof t->detail, "%s %s", v->video_format ? "PAL" : "NTSC",
                 v->display_aspect_ratio == 3 ? "16:9" : "4:3");
    } else if (r->kind == TRK_AUDIO) {
        const audio_attr_t *a = &m->vts_audio_attr[r->k];
        snprintf(t->codec, sizeof t->codec, "%s", audio_name(a->audio_format));
        lang2(a->lang_code, l);
        if (l[0] != '-') snprintf(t->lang, sizeof t->lang, "%s", l);
        unsigned ch = a->channels + 1u;
        int n = snprintf(t->detail, sizeof t->detail, "%s",
                         ch == 1 ? "Mono" : ch == 2 ? "Stereo" : ch == 6 ? "5.1" : "");
        if (!t->detail[0]) n = snprintf(t->detail, sizeof t->detail, "%u ch", ch);
        if (a->code_extension == 3 || a->code_extension == 4)
            snprintf(t->detail + n, sizeof t->detail - (size_t)n, ", %s", L("Kommentar", "commentary"));
        else if (a->code_extension == 2)
            snprintf(t->detail + n, sizeof t->detail - (size_t)n, ", %s",
                     L("Audiodeskription", "audio description"));
    } else {
        const subp_attr_t *sa = &m->vts_subp_attr[r->k];
        snprintf(t->codec, sizeof t->codec, "VobSub");
        lang2(sa->lang_code, l);
        if (l[0] != '-') snprintf(t->lang, sizeof t->lang, "%s", l);
        if (sa->code_extension == 9) snprintf(t->detail, sizeof t->detail, "%s", L("erzwungen", "forced"));
        else if (sa->code_extension >= 13 && sa->code_extension <= 15)
            snprintf(t->detail, sizeof t->detail, "%s", L("Kommentar", "commentary"));
    }
}

/* CSS-scrambled sectors carry scrambling-control bits in the PES header at
   offset 0x14; libdvdcss clears them after unscrambling. A sector that still
   has them set was read without successful decryption. */
int dvd_count_scrambled(dvd_reader_t *dvd, int vts, int *read_ok)
{
    dvd_file_t *f = DVDOpenFile(dvd, vts, DVD_READ_TITLE_VOBS);
    *read_ok = 0;
    if (!f) return 0;

    unsigned char buf[DVD_VIDEO_LB_LEN * 16];
    ssize_t n = DVDReadBlocks(f, 0, 16, buf);
    DVDCloseFile(f);
    if (n <= 0) return 0;

    *read_ok = 1;
    int scrambled = 0;
    for (ssize_t i = 0; i < n; i++)
        if (buf[i * DVD_VIDEO_LB_LEN + 0x14] & 0x30) scrambled++;
    return scrambled;
}

/* Is chapter p the first one of the title to use its PGC? A title lists each
   PGC once (save, size, duration all count it once), wherever it repeats. */
int dvd_pgc_first_use(const ttu_t *ttu, unsigned p)
{
    unsigned pgcn = ttu->ptt[p].pgcn;
    if (!pgcn) return 0;
    for (unsigned q = 0; q < p; q++)
        if (ttu->ptt[q].pgcn == pgcn) return 0;
    return 1;
}

unsigned dvd_title_seconds(const ifo_handle_t *vts, const ttu_t *ttu, const pgc_t **first)
{
    unsigned secs = 0;
    *first = NULL;
    for (unsigned p = 0; p < ttu->nr_of_ptts; p++) {
        unsigned pgcn = ttu->ptt[p].pgcn;
        if (!dvd_pgc_first_use(ttu, p) || pgcn > vts->vts_pgcit->nr_of_pgci_srp) continue;
        const pgc_t *pgc = vts->vts_pgcit->pgci_srp[pgcn - 1].pgc;
        if (!pgc) continue;
        if (!*first) *first = pgc;
        secs += pgc_seconds(pgc);
    }
    return secs;
}

int dvd_info(const char *path, int min_seconds, int verbose)
{
    dvd_log_state st = { .verbose = verbose };
    dvd_reader_t *dvd = dvd_open_logged(path, &st);
    if (!dvd) {
        fprintf(stderr, "libdvdread konnte die DVD nicht oeffnen: %s\n", path);
        return 1;
    }

    ifo_handle_t *vmg = ifoOpen(dvd, 0);
    if (!vmg || !vmg->tt_srpt) {
        fprintf(stderr, "VIDEO_TS.IFO nicht lesbar: %s\n", path);
        if (vmg) ifoClose(vmg);
        DVDClose(dvd);
        return 1;
    }

    char volid[33] = "";
    unsigned char setid[128];
    DVDUDFVolumeInfo(dvd, volid, sizeof volid, setid, sizeof setid);

    printf("Quelle      %s\n", path);
    puts("Typ         DVD-Video");
    if (volid[0]) printf("Volume      %s\n", volid);

    tt_srpt_t *tt = vmg->tt_srpt;
    ifo_handle_t *vts_cache[100] = { 0 };

    /* CSS check on the title set of the first title */
    int read_ok = 0;
    int scr = tt->nr_of_srpts ? dvd_count_scrambled(dvd, tt->title[0].title_set_nr, &read_ok) : 0;
    printf("CSS         ");
    if (!read_ok) puts("unbekannt - Video-Sektoren nicht lesbar");
    else if (scr) printf("ja - NICHT entschluesselt (%s)\n",
                         st.css_missing ? "libdvdcss-2.dll fehlt" : "libdvdcss scheiterte");
    else if (st.css_loaded) puts("lesbar (libdvdcss aktiv)");
    else puts("keins / lesbar");

    printf("\n%u Titel insgesamt, angezeigt ab %d s:\n\n", tt->nr_of_srpts, min_seconds);
    puts("  Nr  VTS     Dauer  Kap  Winkel  Video / Audio / Untertitel");

    for (unsigned i = 0; i < tt->nr_of_srpts; i++) {
        const title_info_t *t = &tt->title[i];
        unsigned ts = t->title_set_nr;
        if (ts == 0 || ts > 99) continue;

        if (!vts_cache[ts]) vts_cache[ts] = ifoOpen(dvd, (int)ts);
        ifo_handle_t *vts = vts_cache[ts];
        if (!vts || !vts->vts_ptt_srpt || !vts->vts_pgcit) continue;
        if (t->vts_ttn == 0 || t->vts_ttn > vts->vts_ptt_srpt->nr_of_srpts) continue;

        const ttu_t *ttu = &vts->vts_ptt_srpt->title[t->vts_ttn - 1];

        const pgc_t *first_pgc = NULL;
        unsigned secs = dvd_title_seconds(vts, ttu, &first_pgc);
        if ((int)secs < min_seconds || !first_pgc) continue;

        const vtsi_mat_t *m = vts->vtsi_mat;
        dvd_trk_ref list[DVD_MAX_TRK];
        int nlist = dvd_track_list(vts, first_pgc, list);
        unsigned na = 0, ns = 0;
        for (int k = 1; k < nlist; k++) { if (list[k].kind == TRK_AUDIO) na++; else ns++; }

        char dur[32];
        fmt_duration(dur, sizeof dur, secs);
        printf("  %2u  %3u  %8s %4u %7u   MPEG-%u %s %s / %u / %u\n",
               i + 1, ts, dur, t->nr_of_ptts, t->nr_of_angles,
               m->vts_video_attr.mpeg_version + 1,
               m->vts_video_attr.video_format ? "PAL" : "NTSC",
               m->vts_video_attr.display_aspect_ratio == 3 ? "16:9" : "4:3",
               na, ns);

        if (verbose) {
            /* numbered as for 'save --tracks' */
            for (int k = 0; k < nlist; k++) {
                dm_track tr;
                dvd_track_describe(vts, &list[k], &tr);
                printf("    %4d  %-8s %-7s %-3s %s\n", k + 1,
                       tr.kind == TRK_VIDEO ? "Video" : tr.kind == TRK_AUDIO ? "Audio" : "Untert.",
                       tr.codec, lang_or_dash(tr.lang), tr.detail);
            }
        }
    }

    for (int k = 0; k < 100; k++) if (vts_cache[k]) ifoClose(vts_cache[k]);
    ifoClose(vmg);
    DVDClose(dvd);
    return 0;
}
