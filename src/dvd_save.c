/* DVD title -> MKV.
   The cells of the title's program chains are read with libdvdread (decrypted
   by libdvdcss if present) and handed to ffmpeg as one MPEG program stream
   (demuxer "mpeg"); Matroska is written with stream copy. DVD LPCM is
   converted losslessly to plain PCM.

   Timestamps: every cell may start a new clock (a new VOB, an STC
   discontinuity). The NAV pack of each VOBU carries the presentation start
   and end time of that VOBU, so a cell's own time range is known exactly.
   Title time of a packet = ts - cell_start_ptm + sum of the previous cells'
   durations, with the cell found by the packet's byte position.
   SPDX-License-Identifier: GPL-3.0-or-later */
#include "dvd_disc.h"
#include "mux.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include <dvdread/nav_read.h>
#include <dvdread/nav_types.h>

#include <libavutil/mem.h>

#define SECT          DVD_VIDEO_LB_LEN          /* 2048 */
#define LINEAR_SECTS  512                       /* 1 MB per read */
#define MAX_VOBU      1024                      /* sectors, as libdvdread's play_title */
#define PCI_START     45                        /* PCI data inside a NAV pack */
#define WRAP33        (INT64_C(1) << 33)
#define MAX_BAD_RUN   10000u                    /* ~20 MB unreadable in a row: give up */

/* ---- the title as a list of cells ---------------------------------------- */

typedef struct {
    uint32_t first, last;   /* sectors in the title set's VOBs */
    int      walk;          /* interleaved: follow the NAV packs */
    unsigned pgc_i;         /* index into the title's PGC list */
    unsigned cellno;        /* 1-based cell number inside that PGC */
    /* filled while reading */
    uint64_t off;           /* byte offset of the cell in the stream */
    int64_t  s_ptm, e_ptm;  /* presentation range, -1 = not seen */
    int64_t  start;         /* title time of the cell start */
} cell_seg;

typedef struct {
    dvd_file_t *f;
    cell_seg   *seg;
    unsigned    nseg, cur, done_upto;   /* done_upto: start times computed below this */
    int         started;
    uint32_t    pos;
    uint8_t    *buf;
    size_t      len, at;
    uint64_t    bytes;
    int         read_error;
    unsigned    nav_fallback;
    uint64_t    skipped;    /* sectors replaced by zeros (dm_skip_errors) */
    unsigned    bad_run;    /* consecutive bad sectors, across reads */
    uint32_t    run_start;  /* first sector of that run */
} dvd_io;

static int is_nav(const uint8_t *p)
{
    return p[0] == 0 && p[1] == 0 && p[2] == 1 && p[3] == 0xba &&
           p[38] == 0 && p[39] == 0 && p[40] == 1 && p[41] == 0xbf &&
           p[1024] == 0 && p[1025] == 0 && p[1026] == 1 && p[1027] == 0xbf;
}

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void scan_nav(cell_seg *c, const uint8_t *buf, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *s = buf + (size_t)i * SECT;
        if (!is_nav(s)) continue;
        /* pci_gi: lbn(4) cat(2) zero(2) uop(4) s_ptm(4) e_ptm(4) */
        uint32_t sp = be32(s + PCI_START + 12), ep = be32(s + PCI_START + 16);
        if (ep == 0 && sp == 0) continue;
        if (c->s_ptm < 0) c->s_ptm = sp;
        c->e_ptm = ep;
    }
}

#ifdef DM_FAULT
/* test builds only: DM_FAULT_DVD=first-last makes these sectors unreadable */
static ssize_t read_raw(dvd_file_t *f, uint32_t at, uint32_t n, uint8_t *buf)
{
    static long a = -1, b = -1;
    static int init;
    if (!init) {
        const char *e = getenv("DM_FAULT_DVD");
        init = 1;
        if (e && sscanf(e, "%ld-%ld", &a, &b) != 2) a = b = -1;
    }
    if (a >= 0 && (long)at <= b && (long)(at + n - 1) >= a) return -1;
    return DVDReadBlocks(f, (int)at, n, buf);
}
#else
static ssize_t read_raw(dvd_file_t *f, uint32_t at, uint32_t n, uint8_t *buf)
{
    return DVDReadBlocks(f, (int)at, n, buf);
}
#endif

/* Reads n sectors into io->buf. With dm_skip_errors a failed read is
   repeated sector by sector and unreadable sectors become zeros: byte
   offsets (and so the cell mapping) stay intact, and the demuxer resyncs at
   the next pack. After 32 bad sectors in a row it reads in steps of 16
   sectors (each failing read can take seconds), so data after the damage is
   still recovered. */
static int read_blocks(dvd_io *io, uint32_t at, uint32_t n)
{
    if (read_raw(io->f, at, n, io->buf) == (ssize_t)n) { io->bad_run = 0; return 0; }
    if (!dm_skip_errors) {
        io->read_error = 1;
        dm_log(L("\nLesefehler bei Sektor %u. %s\n", "\nRead error at sector %u. %s\n"), at,
               L("Defekte Sektoren lassen sich überspringen: Option „Defekte Sektoren überspringen“ bzw. --skip-errors", "Bad sectors can be skipped: option “Skip bad sectors” or --skip-errors"));
        return -1;
    }
    unsigned bad = 0;
    uint32_t first_bad = 0;
    for (uint32_t i = 0; i < n;) {
        /* each failing read can take seconds: honour Cancel here, the packet
           loop is not reached while the demuxer resyncs over zeros */
        if (dm_cancel) { io->read_error = 1; return -1; }
        uint32_t step = io->bad_run >= 32 ? (n - i < 16 ? n - i : 16) : 1;
        uint8_t *s = io->buf + (size_t)i * SECT;
        if (read_raw(io->f, at + i, step, s) == (ssize_t)step) { io->bad_run = 0; i += step; continue; }
        if (!bad) first_bad = at + i;
        if (!io->bad_run) io->run_start = at + i;
        memset(s, 0, (size_t)step * SECT);
        bad += step;
        io->bad_run += step;
        i += step;
        if (io->bad_run > MAX_BAD_RUN) {   /* the disc or drive is gone */
            io->skipped += bad;
            io->read_error = 1;
            dm_log(L("\nMehr als %u defekte Sektoren am Stück (ab Sektor %u) – Abbruch\n",
                     "\nMore than %u bad sectors in a row (from sector %u) – giving up\n"),
                   MAX_BAD_RUN, io->run_start);
            return -1;
        }
    }
    if (bad) {
        io->skipped += bad;
        dm_log(L("\n%u defekte Sektoren übersprungen (ab Sektor %u)\n",
                 "\n%u bad sectors skipped (from sector %u)\n"), bad, first_bad);
    }
    return 0;
}

/* Fills io->buf with the next piece of the title. 1 = data, 0 = end, -1 = error */
static int refill(dvd_io *io)
{
    for (;;) {
        if (io->cur >= io->nseg) return 0;
        cell_seg *c = &io->seg[io->cur];
        if (!io->started) {
            io->started = 1;
            io->pos = c->first;
            c->off = io->bytes;
        }
        if (io->pos > c->last) { io->cur++; io->started = 0; continue; }

        uint32_t n, next;
        if (c->walk) {
            /* interleaved cell (angles, seamless branching): the NAV pack's
               search info says where this cell's next VOBU is */
            if (read_blocks(io, io->pos, 1) < 0) return -1;
            if (!is_nav(io->buf)) { c->walk = 0; io->nav_fallback++; continue; }
            dsi_t dsi;
            navRead_DSI(&dsi, io->buf + DSI_START_BYTE);
            uint32_t size = dsi.dsi_gi.vobu_ea;
            if (size + 1 > MAX_VOBU) { c->walk = 0; io->nav_fallback++; continue; }
            next = dsi.vobu_sri.next_vobu != SRI_END_OF_CELL
                       ? io->pos + (dsi.vobu_sri.next_vobu & 0x3fffffff)
                       : io->pos + size + 1;
            if (next <= io->pos) next = c->last + 1;
            n = size + 1;
            if (io->pos + n - 1 > c->last) n = c->last - io->pos + 1;
        } else {
            n = c->last - io->pos + 1;
            if (n > LINEAR_SECTS) n = LINEAR_SECTS;
            next = io->pos + n;
        }
        if (read_blocks(io, io->pos, n) < 0) return -1;
        scan_nav(c, io->buf, n);
        io->pos = next;
        io->len = (size_t)n * SECT;
        io->at = 0;
        io->bytes += io->len;
        return 1;
    }
}

static int io_read(void *opaque, uint8_t *dst, int size)
{
    dvd_io *io = opaque;
    if (io->read_error) return AVERROR(EIO);   /* ffmpeg retries: report once */
    if (io->at >= io->len) {
        int r = refill(io);
        if (r < 0) return AVERROR(EIO);
        if (r == 0) return AVERROR_EOF;
    }
    size_t n = io->len - io->at;
    if (n > (size_t)size) n = (size_t)size;
    memcpy(dst, io->buf + io->at, n);
    io->at += n;
    return (int)n;
}

/* ---- timestamps ----------------------------------------------------------- */

static int64_t wrap_diff(int64_t a, int64_t b)
{
    int64_t d = (a - b) % WRAP33;
    if (d < 0) d += WRAP33;
    if (d >= WRAP33 / 2) d -= WRAP33;
    return d;
}

/* Computes the title start time of every cell below `upto` (those are fully
   read). A cell without NAV info continues the previous clock. */
static void compute_starts(dvd_io *io, unsigned upto)
{
    for (unsigned i = io->done_upto; i < upto && i < io->nseg; i++) {
        cell_seg *c = &io->seg[i];
        if (i == 0) { c->start = 0; }
        else {
            cell_seg *p = &io->seg[i - 1];
            int64_t dur = p->s_ptm >= 0 ? wrap_diff(p->e_ptm, p->s_ptm) : 0;
            if (dur < 0) dur = 0;
            c->start = p->start + dur;
        }
        if (c->s_ptm < 0 && i > 0) {   /* no NAV pack seen: assume continuity */
            cell_seg *p = &io->seg[i - 1];
            c->s_ptm = p->e_ptm >= 0 ? p->e_ptm : 0;
            c->e_ptm = c->s_ptm;
        }
        io->done_upto = i + 1;
    }
}

static unsigned cell_for_pos(dvd_io *io, int64_t pos, unsigned *cur)
{
    if (pos >= 0) {
        while (*cur + 1 < io->nseg && io->seg[*cur + 1].off != UINT64_MAX &&
               (uint64_t)pos >= io->seg[*cur + 1].off) (*cur)++;
        while (*cur > 0 && (uint64_t)pos < io->seg[*cur].off) (*cur)--;
    }
    compute_starts(io, *cur + 1);
    return *cur;
}

/* Does ts belong to cell i's clock? (with 1 s slack for audio/subtitle lead) */
static int ts_fits(const dvd_io *io, unsigned i, int64_t ts)
{
    const cell_seg *c = &io->seg[i];
    if (c->s_ptm < 0) return 0;
    int64_t d = wrap_diff(ts, c->s_ptm);
    int64_t len = wrap_diff(c->e_ptm, c->s_ptm);
    return d >= -90000 && d <= len + 90000;
}

static int64_t to_title_time(int64_t ts, const cell_seg *c)
{
    if (ts == AV_NOPTS_VALUE) return ts;
    return wrap_diff(ts, c->s_ptm < 0 ? 0 : c->s_ptm) + c->start;
}

/* Which cell's clock does a packet use?
   1. A packet without byte position (ffmpeg's parsers put it together) that
      continues its track seamlessly in the track's previous cell stays
      there: neighbouring cells may have overlapping clock ranges, so the
      timestamp alone is ambiguous.
   2. Otherwise the byte position decides.
   3. Audio at a cell end is often muxed into the next cell's bytes: if the
      timestamp does not fit the position's cell, a neighbour that fits wins. */
static unsigned cell_for_packet(dvd_io *io, const AVPacket *pkt, unsigned *cur,
                                int last_cell, int64_t last_dts)
{
    unsigned i = cell_for_pos(io, pkt->pos, cur);
    int64_t ts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
    if (ts == AV_NOPTS_VALUE) return i;

    if (pkt->pos < 0 && last_cell >= 0 && (unsigned)last_cell != i &&
        last_dts != AV_NOPTS_VALUE && ts_fits(io, (unsigned)last_cell, ts)) {
        int64_t d = to_title_time(ts, &io->seg[last_cell]) - last_dts;
        if (d >= -4500 && d <= 18000) return (unsigned)last_cell;   /* -0.05 .. +0.2 s */
    }
    if (ts_fits(io, i, ts)) return i;
    if (i > 0 && ts_fits(io, i - 1, ts)) return i - 1;
    if (i + 1 < io->done_upto && ts_fits(io, i + 1, ts)) return i + 1;
    return i;
}

/* ---- title selection ------------------------------------------------------ */

typedef struct {
    int           title;       /* 1-based global title number */
    unsigned      vtsn;
    ifo_handle_t *vts;
    const ttu_t  *ttu;
    unsigned      secs;
} dvd_pick;

/* title_no 0 = longest title of at least min_seconds */
static int pick_title(dvd_reader_t *dvd, const ifo_handle_t *vmg, int title_no,
                      int min_seconds, dvd_pick *out)
{
    const tt_srpt_t *tt = vmg->tt_srpt;
    int best = -1;
    unsigned best_secs = 0;

    for (unsigned i = 0; i < tt->nr_of_srpts; i++) {
        if (title_no && (int)i + 1 != title_no) continue;
        const title_info_t *t = &tt->title[i];
        if (t->title_set_nr == 0 || t->title_set_nr > 99) continue;
        ifo_handle_t *vts = ifoOpen(dvd, t->title_set_nr);
        if (!vts) continue;
        unsigned secs = 0;
        if (vts->vts_ptt_srpt && vts->vts_pgcit && t->vts_ttn &&
            t->vts_ttn <= vts->vts_ptt_srpt->nr_of_srpts) {
            const pgc_t *first;
            secs = dvd_title_seconds(vts, &vts->vts_ptt_srpt->title[t->vts_ttn - 1], &first);
            if (!first) secs = 0;
        }
        int ok = secs > 0 && (title_no || (int)secs >= min_seconds) && secs > best_secs;
        if (ok) {
            if (out->vts) ifoClose(out->vts);
            out->title = (int)i + 1;
            out->vtsn = t->title_set_nr;
            out->vts = vts;
            out->ttu = &vts->vts_ptt_srpt->title[t->vts_ttn - 1];
            out->secs = secs;
            best = (int)i;
            best_secs = secs;
        } else {
            ifoClose(vts);
        }
    }
    return best;
}

/* PGCs of the title in PTT order, each once, with the program it starts at */
typedef struct { unsigned pgcn; const pgc_t *pgc; unsigned first_pgn; } title_pgc;

static unsigned title_pgcs(const dvd_pick *t, title_pgc *list, unsigned max)
{
    unsigned n = 0;
    const pgcit_t *pgcit = t->vts->vts_pgcit;
    for (unsigned p = 0; p < t->ttu->nr_of_ptts; p++) {
        unsigned pgcn = t->ttu->ptt[p].pgcn;
        if (pgcn == 0 || pgcn > pgcit->nr_of_pgci_srp || !pgcit->pgci_srp[pgcn - 1].pgc) continue;
        int seen = 0;
        for (unsigned k = 0; k < n; k++) if (list[k].pgcn == pgcn) seen = 1;
        if (seen || n == max) continue;
        list[n].pgcn = pgcn;
        list[n].pgc = pgcit->pgci_srp[pgcn - 1].pgc;
        list[n].first_pgn = t->ttu->ptt[p].pgn;
        n++;
    }
    return n;
}

/* Cells to read, angle 1 only. Follows libdvdread's play_title example. */
static cell_seg *build_cells(const title_pgc *pg, unsigned npg, unsigned *nseg, uint64_t *total)
{
    unsigned cap = 0;
    for (unsigned i = 0; i < npg; i++) cap += pg[i].pgc->nr_of_cells;
    cell_seg *seg = calloc(cap ? cap : 1, sizeof *seg);
    if (!seg) return NULL;

    unsigned n = 0;
    *total = 0;
    for (unsigned i = 0; i < npg; i++) {
        const pgc_t *pgc = pg[i].pgc;
        if (!pgc->cell_playback || !pgc->program_map || !pgc->nr_of_programs) continue;
        unsigned pgn = pg[i].first_pgn ? pg[i].first_pgn : 1;
        if (pgn > pgc->nr_of_programs) pgn = 1;
        unsigned cell = pgc->program_map[pgn - 1] ? pgc->program_map[pgn - 1] - 1u : 0;

        while (cell < pgc->nr_of_cells) {
            const cell_playback_t *cp = &pgc->cell_playback[cell];
            unsigned next = cell + 1;
            if (cp->block_type == BLOCK_TYPE_ANGLE_BLOCK) {
                /* angle 1 is the first cell of the block; skip the others */
                while (next < pgc->nr_of_cells &&
                       pgc->cell_playback[next - 1].block_mode != BLOCK_MODE_LAST_CELL) next++;
            }
            if (cp->last_sector >= cp->first_sector) {
                cell_seg *s = &seg[n++];
                s->first = cp->first_sector;
                s->last = cp->last_sector;
                s->walk = cp->interleaved;
                s->pgc_i = i;
                s->cellno = cell + 1;
                s->off = UINT64_MAX;
                s->s_ptm = s->e_ptm = -1;
                *total += (uint64_t)(cp->last_sector - cp->first_sector + 1) * SECT;
            }
            cell = next;
        }
    }
    *nseg = n;
    return seg;
}

/* ---- streams -------------------------------------------------------------- */

typedef struct {
    int        id;          /* mpeg demuxer stream id (start code / substream) */
    stream_map sm;
    int64_t    last_dts;    /* title time of the last written packet */
    int        last_cell;   /* cell of the previous packet, -1 = none */
} dvd_track;

static const char *audio_fmt(unsigned f)
{
    switch (f) {
    case 0: return "AC3";
    case 2: case 3: return "MPEG";
    case 4: return "LPCM";
    case 6: return "DTS";
    default: return NULL;
    }
}

static int audio_id(unsigned fmt, unsigned phys)
{
    switch (fmt) {
    case 0: return 0x80 + (int)phys;
    case 2: case 3: return 0x1c0 + (int)phys;
    case 4: return 0xa0 + (int)phys;
    case 6: return 0x88 + (int)phys;
    default: return -1;
    }
}

static void set_lang2(AVStream *st, uint16_t code)
{
    char l[3] = { (char)(code >> 8), (char)(code & 0xff), 0 };
    if (l[0] >= 'a' && l[0] <= 'z' && l[1] >= 'a' && l[1] <= 'z')
        av_dict_set(&st->metadata, "language", l, 0);   /* ffmpeg maps 639-1 -> 639-2/B */
}

static AVStream *find_input(AVFormatContext *ifmt, int id)
{
    for (unsigned k = 0; k < ifmt->nb_streams; k++)
        if (ifmt->streams[k]->id == id) return ifmt->streams[k];
    return NULL;
}

static uint8_t clamp8(double v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)(v + 0.5); }

/* VobSub CodecPrivate: frame size and the PGC's palette as RGB */
static int vobsub_extradata(AVCodecParameters *par, const pgc_t *pgc, int w, int h)
{
    char txt[512];
    int n = snprintf(txt, sizeof txt, "size: %dx%d\npalette: ", w, h);
    for (int i = 0; i < 16; i++) {
        uint32_t p = pgc->palette[i];
        double y = (p >> 16) & 0xff, cr = (p >> 8) & 0xff, cb = p & 0xff;
        uint8_t r = clamp8(y + 1.402 * (cr - 128));
        uint8_t g = clamp8(y - 0.344136 * (cb - 128) - 0.714136 * (cr - 128));
        uint8_t b = clamp8(y + 1.772 * (cb - 128));
        n += snprintf(txt + n, sizeof txt - (size_t)n, "%02x%02x%02x%s", r, g, b, i < 15 ? ", " : "\n");
    }
    par->extradata = av_mallocz((size_t)n + 1 + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!par->extradata) return -1;
    memcpy(par->extradata, txt, (size_t)n + 1);
    par->extradata_size = n + 1;
    return 0;
}

static int map_streams(AVFormatContext *ifmt, AVFormatContext *ofmt, const ifo_handle_t *vts,
                       const pgc_t *pgc, dvd_track *trk, unsigned *ntrk,
                       const dm_tracks *tracks, int verbose)
{
    const vtsi_mat_t *m = vts->vtsi_mat;
    dvd_trk_ref list[DVD_MAX_TRK];
    int nlist = dvd_track_list(vts, pgc, list);
    *ntrk = 0;

    /* video */
    AVStream *vin = NULL;
    for (unsigned k = 0; k < ifmt->nb_streams; k++)
        if (ifmt->streams[k]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { vin = ifmt->streams[k]; break; }
    if (!vin || vin->codecpar->width == 0) { dm_log(L("Keine Videospur gefunden\n", "No video track found\n")); return -1; }
    AVStream *ost = avformat_new_stream(ofmt, NULL);
    if (!ost || avcodec_parameters_copy(ost->codecpar, vin->codecpar) < 0) return -1;
    ost->codecpar->codec_tag = 0;
    ost->time_base = TS90;
    ost->sample_aspect_ratio = vin->codecpar->sample_aspect_ratio;
    /* frame rate from the sequence header (25 or 30000/1001); without it
       readers guess it from the millisecond timestamps (30/1 for NTSC) */
    ost->avg_frame_rate = vin->codecpar->framerate.num > 0 ? vin->codecpar->framerate
                                                           : vin->avg_frame_rate;
    ost->disposition = AV_DISPOSITION_DEFAULT;
    trk[*ntrk] = (dvd_track){ .id = vin->id, .sm = { .out = ost->index }, .last_dts = AV_NOPTS_VALUE, .last_cell = -1 };
    (*ntrk)++;
    int vw = vin->codecpar->width, vh = vin->codecpar->height;

    /* audio, in the disc's logical order */
    int first_audio = 1;
    for (int li = 1; li < nlist; li++) {
        if (list[li].kind != TRK_AUDIO || !dm_keep(tracks, li)) continue;
        unsigned k = list[li].k, phys = list[li].phys;
        const audio_attr_t *a = &m->vts_audio_attr[k];
        int id = audio_id(a->audio_format, phys);
        const char *fmt = audio_fmt(a->audio_format);
        AVStream *ist = id >= 0 ? find_input(ifmt, id) : NULL;
        if (!ist || ist->codecpar->sample_rate == 0 || ist->codecpar->ch_layout.nb_channels == 0) {
            dm_log(L("  Tonspur %u (%s) übersprungen: %s\n", "  Audio track %u (%s) skipped: %s\n"),
                   k + 1, fmt ? fmt : "?",
                   ist ? L("Parameter unbekannt", "unknown parameters")
                       : L("nicht im Datenstrom gefunden", "not found in the stream"));
            continue;
        }
        ost = avformat_new_stream(ofmt, NULL);
        if (!ost) return -1;
        dvd_track *t = &trk[*ntrk];
        *t = (dvd_track){ .id = id, .sm = { .out = ost->index }, .last_dts = AV_NOPTS_VALUE, .last_cell = -1 };
        if (is_disc_pcm(ist->codecpar->codec_id)) {
            if (pcm_open(&t->sm, ist->codecpar, ost) < 0) {
                dm_log(L("  LPCM-Umwandlung für Tonspur %u fehlgeschlagen\n",
                         "  LPCM conversion for audio track %u failed\n"), k + 1);
                stream_map_free(&t->sm);
                return -1;
            }
        } else {
            if (avcodec_parameters_copy(ost->codecpar, ist->codecpar) < 0) return -1;
            ost->codecpar->codec_tag = 0;
        }
        (*ntrk)++;
        ost->time_base = TS90;
        set_lang2(ost, a->lang_code);

        char title[80];
        int ch = ist->codecpar->ch_layout.nb_channels;
        const char *cd = channel_desc(ch);
        int n = cd ? snprintf(title, sizeof title, "%s %s", fmt, cd)
                   : snprintf(title, sizeof title, "%s %dch", fmt, ch);
        if (a->code_extension == 3 || a->code_extension == 4)
            snprintf(title + n, sizeof title - (size_t)n, " Kommentar");
        else if (a->code_extension == 2)
            snprintf(title + n, sizeof title - (size_t)n, " Audiodeskription");
        av_dict_set(&ost->metadata, "title", title, 0);
        ost->disposition = first_audio ? AV_DISPOSITION_DEFAULT : 0;
        if (a->code_extension == 3 || a->code_extension == 4) ost->disposition |= AV_DISPOSITION_COMMENT;
        if (a->code_extension == 2) ost->disposition |= AV_DISPOSITION_VISUAL_IMPAIRED;
        first_audio = 0;
        if (verbose) dm_log(L("  Spur %d: 0x%03x %s\n", "  Track %d: 0x%03x %s\n"), ost->index, id, title);
    }

    /* subtitles: created from the IFO, because a subtitle stream often shows
       up in the data only long after the start */
    for (int li = 1; li < nlist; li++) {
        if (list[li].kind != TRK_SUB || !dm_keep(tracks, li)) continue;
        unsigned k = list[li].k, phys = list[li].phys;
        const subp_attr_t *sa = &m->vts_subp_attr[k];

        ost = avformat_new_stream(ofmt, NULL);
        if (!ost) return -1;
        ost->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
        ost->codecpar->codec_id = AV_CODEC_ID_DVD_SUBTITLE;
        ost->codecpar->width = vw;
        ost->codecpar->height = vh;
        if (vobsub_extradata(ost->codecpar, pgc, vw, vh) < 0) return -1;
        ost->time_base = TS90;
        set_lang2(ost, sa->lang_code);
        ost->disposition = 0;
        if (sa->code_extension == 9) {
            ost->disposition |= AV_DISPOSITION_FORCED;
            av_dict_set(&ost->metadata, "title", "Erzwungen", 0);
        } else if (sa->code_extension >= 13 && sa->code_extension <= 15) {
            ost->disposition |= AV_DISPOSITION_COMMENT;
            av_dict_set(&ost->metadata, "title", "Kommentar", 0);
        }
        trk[*ntrk] = (dvd_track){ .id = 0x20 + (int)phys, .sm = { .out = ost->index },
                                  .last_dts = AV_NOPTS_VALUE, .last_cell = -1 };
        (*ntrk)++;
        if (verbose) dm_log(L("  Spur %d: 0x%02x VobSub\n", "  Track %d: 0x%02x VobSub\n"), ost->index, 0x20 + phys);
    }
    return 0;
}

static dvd_track *track_for(dvd_track *trk, unsigned ntrk, int id)
{
    for (unsigned i = 0; i < ntrk; i++) if (trk[i].id == id) return &trk[i];
    return NULL;
}

/* timestamps in TS90 */
static int emit(AVFormatContext *ofmt, dvd_track *t, AVPacket *pkt, AVPacket *opkt)
{
    if (t->sm.dec) {
        int r = pcm_write(&t->sm, pkt, ofmt, opkt);
        av_packet_unref(pkt);
        return r;
    }
    AVStream *ost = ofmt->streams[t->sm.out];
    av_packet_rescale_ts(pkt, TS90, ost->time_base);
    pkt->stream_index = t->sm.out;
    return av_interleaved_write_frame(ofmt, pkt);
}

/* ---- MPEG video: missing PTS ---------------------------------------------- */

/* A DVD carries a PTS only on some pictures; ffmpeg's demuxer leaves the
   others without one, and Matroska needs it. For MPEG-1/2 the rule is simple:
   a B picture is shown when decoded (pts = dts), a reference picture (I/P)
   is shown when the next reference picture is decoded (pts = that dts).
   So video packets are held back from one reference picture to the next. */
#define VQ_MAX 64

typedef struct {
    AVPacket *q[VQ_MAX];   /* q[0] is the reference picture, then its B pictures */
    unsigned  n;
    int64_t   dur;         /* one frame in TS90 */
} video_queue;

static int is_mpeg_video(enum AVCodecID id)
{
    return id == AV_CODEC_ID_MPEG2VIDEO || id == AV_CODEC_ID_MPEG1VIDEO;
}

/* picture_coding_type of the first picture header: 1 I, 2 P, 3 B, 0 none */
static int pict_type(const AVPacket *p)
{
    const uint8_t *d = p->data;
    for (int i = 0; i + 5 < p->size; i++)
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1 && d[i + 3] == 0)
            return (d[i + 5] >> 3) & 7;
    return 0;
}

static int vq_flush(video_queue *vq, int64_t next_ref_dts, AVFormatContext *ofmt,
                    dvd_track *t, AVPacket *opkt)
{
    if (!vq->n) return 0;
    AVPacket *ref = vq->q[0];
    if (ref->pts == AV_NOPTS_VALUE) {
        if (next_ref_dts != AV_NOPTS_VALUE) ref->pts = next_ref_dts;
        else {   /* end of title: shown after the last queued picture */
            int64_t m = ref->dts;
            for (unsigned i = 1; i < vq->n; i++)
                if (vq->q[i]->dts != AV_NOPTS_VALUE && vq->q[i]->dts > m) m = vq->q[i]->dts;
            ref->pts = m == AV_NOPTS_VALUE ? AV_NOPTS_VALUE : m + vq->dur;
        }
    }
    int r = 0;
    for (unsigned i = 0; i < vq->n; i++) {
        AVPacket *p = vq->q[i];
        if (p->pts == AV_NOPTS_VALUE) p->pts = p->dts;
        if (r >= 0) r = emit(ofmt, t, p, opkt);
        av_packet_free(&vq->q[i]);
    }
    vq->n = 0;
    return r;
}

static int vq_push(video_queue *vq, AVPacket *pkt, AVFormatContext *ofmt, dvd_track *t, AVPacket *opkt)
{
    int type = pict_type(pkt);
    int r;
    if (type != 3) {                         /* reference picture (or unknown) */
        if ((r = vq_flush(vq, pkt->dts, ofmt, t, opkt)) < 0) return r;
    } else if (vq->n == 0 || vq->n == VQ_MAX) {
        if ((r = vq_flush(vq, AV_NOPTS_VALUE, ofmt, t, opkt)) < 0) return r;
        if (pkt->pts == AV_NOPTS_VALUE) pkt->pts = pkt->dts;
        return emit(ofmt, t, pkt, opkt);
    }
    AVPacket *p = av_packet_alloc();
    if (!p) return AVERROR(ENOMEM);
    av_packet_move_ref(p, pkt);
    vq->q[vq->n++] = p;
    return 0;
}

/* ---- writing with cell-end handling ------------------------------------- */

typedef struct {
    AVFormatContext *ofmt;
    AVPacket        *opkt;
    video_queue     *vq;
    dvd_io          *io;
    int              video_mpv;
    uint64_t         fixed;
} dvd_writer;

/* Writes one packet (title time, TS90). Keeps each track's DTS monotonic:
   a late leftover is dropped for audio/subtitles, clamped for video. */
static int put(dvd_writer *w, dvd_track *t, AVPacket *pkt, int is_video)
{
    if (pkt->dts != AV_NOPTS_VALUE && t->last_dts != AV_NOPTS_VALUE && pkt->dts < t->last_dts) {
        w->fixed++;
        if (!is_video) { av_packet_unref(pkt); return 0; }
        pkt->dts = t->last_dts;
        if (pkt->pts != AV_NOPTS_VALUE && pkt->pts < pkt->dts) pkt->pts = pkt->dts;
    }
    if (pkt->dts != AV_NOPTS_VALUE) t->last_dts = pkt->dts;
    if (is_video && w->video_mpv) return vq_push(w->vq, pkt, w->ofmt, t, w->opkt);
    return emit(w->ofmt, t, pkt, w->opkt);
}

/* ---- chapters ------------------------------------------------------------- */

/* Chapter = PTT; it starts at the entry cell of its program. Times come from
   the measured cells, so they match the packet timestamps exactly. */
static int add_chapters(AVFormatContext *ofmt, const dvd_pick *t, const title_pgc *pg,
                        unsigned npg, dvd_io *io)
{
    unsigned n = t->ttu->nr_of_ptts;
    if (n < 2) return 0;
    compute_starts(io, io->nseg);
    const cell_seg *last = &io->seg[io->nseg - 1];
    int64_t end = last->start + (last->s_ptm >= 0 ? wrap_diff(last->e_ptm, last->s_ptm) : 0);

    int64_t *start = calloc(n, sizeof *start);
    if (!start) return -1;
    unsigned nc = 0;
    for (unsigned p = 0; p < n; p++) {
        const ptt_info_t *pt = &t->ttu->ptt[p];
        unsigned pi = npg;
        for (unsigned k = 0; k < npg; k++) if (pg[k].pgcn == pt->pgcn) pi = k;
        if (pi == npg || pt->pgn == 0 || pt->pgn > pg[pi].pgc->nr_of_programs) continue;
        unsigned cellno = pg[pi].pgc->program_map[pt->pgn - 1];
        for (unsigned s = 0; s < io->nseg; s++) {
            if (io->seg[s].pgc_i == pi && io->seg[s].cellno == cellno) {
                if (!nc || io->seg[s].start > start[nc - 1]) start[nc++] = io->seg[s].start;
                break;
            }
        }
    }
    if (nc < 2) { free(start); return 0; }

    ofmt->chapters = av_calloc(nc, sizeof *ofmt->chapters);
    if (!ofmt->chapters) { free(start); return -1; }
    for (unsigned i = 0; i < nc; i++) {
        AVChapter *ch = av_mallocz(sizeof *ch);
        if (!ch) { free(start); return -1; }
        ch->id = (int64_t)i + 1;
        ch->time_base = TS90;
        ch->start = start[i];
        ch->end = i + 1 < nc ? start[i + 1] : (end > start[i] ? end : start[i]);
        char name[32];
        snprintf(name, sizeof name, "Kapitel %02u", i + 1);
        av_dict_set(&ch->metadata, "title", name, 0);
        ofmt->chapters[ofmt->nb_chapters++] = ch;
    }
    free(start);
    return 0;
}

/* ---- main ----------------------------------------------------------------- */

int dvd_save(const char *path, const char *out, int title_no, int min_seconds,
             const dm_tracks *tracks, int verbose)
{
    int rc = 1, r;
    dvd_log_state st = { .verbose = verbose };
    dvd_reader_t *dvd = NULL;
    ifo_handle_t *vmg = NULL;
    dvd_pick pick = { 0 };
    dvd_io io = { 0 };
    AVFormatContext *ifmt = NULL, *ofmt = NULL;
    AVIOContext *avio = NULL;
    AVPacket *pkt = NULL, *opkt = NULL;
    dvd_track trk[DVD_MAX_TRK];
    unsigned ntrk = 0;
    video_queue vq = { 0 };
    int created = 0;
    title_pgc *pg = NULL;

    av_log_set_level(verbose ? AV_LOG_WARNING : AV_LOG_ERROR);

    dvd = dvd_open_logged(path, &st);
    if (!dvd) { dm_log(L("libdvdread konnte die DVD nicht öffnen: %s\n", "libdvdread could not open the DVD: %s\n"), path); return 1; }
    vmg = ifoOpen(dvd, 0);
    if (!vmg || !vmg->tt_srpt) { dm_log(L("VIDEO_TS.IFO nicht lesbar: %s\n", "VIDEO_TS.IFO not readable: %s\n"), path); goto done; }

    if (pick_title(dvd, vmg, title_no, min_seconds, &pick) < 0) {
        dm_log(L("Titel nicht gefunden (siehe 'discmux info')\n", "Title not found (see 'discmux info')\n"));
        goto done;
    }

    int read_ok;
    if (dvd_count_scrambled(dvd, (int)pick.vtsn, &read_ok) > 0) {
        dm_log(L("Disc ist CSS-verschlüsselt und nicht lesbar (%s)\n",
                 "Disc is CSS-encrypted and cannot be read (%s)\n"),
               st.css_missing ? L("libdvdcss-2.dll fehlt", "libdvdcss-2.dll missing")
                              : L("libdvdcss scheiterte", "libdvdcss failed"));
        goto done;
    }

    /* a title may use one PGC per chapter: room for all of them */
    pg = calloc(pick.ttu->nr_of_ptts ? pick.ttu->nr_of_ptts : 1, sizeof *pg);
    if (!pg) goto done;
    unsigned npg = title_pgcs(&pick, pg, pick.ttu->nr_of_ptts);
    uint64_t total = 0;
    io.seg = build_cells(pg, npg, &io.nseg, &total);
    if (!io.seg || !io.nseg) { dm_log(L("Titel hat keine Zellen\n", "Title has no cells\n")); goto done; }

    char dur[32];
    fmt_duration(dur, sizeof dur, pick.secs);
    dm_log(L("Titel %d: VTS %u, %s, %u Kapitel, %u Zellen, %.2f GB -> %s\n",
             "Title %d: VTS %u, %s, %u chapters, %u cells, %.2f GB -> %s\n"), pick.title,
           pick.vtsn, dur, pick.ttu->nr_of_ptts, io.nseg, (double)total / 1e9, out);

    io.f = DVDOpenFile(dvd, (int)pick.vtsn, DVD_READ_TITLE_VOBS);
    io.buf = malloc((size_t)MAX_VOBU * SECT);
    if (!io.f || !io.buf) { dm_log(L("Titel-VOBs nicht lesbar\n", "Title VOBs not readable\n")); goto done; }

    /* ---- input */
    unsigned char *iobuf = av_malloc(65536);
    if (!iobuf) goto done;
    avio = avio_alloc_context(iobuf, 65536, 0, &io, io_read, NULL, NULL);
    if (!avio) { av_free(iobuf); goto done; }
    ifmt = avformat_alloc_context();
    if (!ifmt) goto done;
    ifmt->pb = avio;
    ifmt->flags |= AVFMT_FLAG_CUSTOM_IO;

    AVDictionary *opt = NULL;
    av_dict_set(&opt, "probesize", "50000000", 0);
    av_dict_set(&opt, "analyzeduration", "30000000", 0);
    r = avformat_open_input(&ifmt, NULL, av_find_input_format("mpeg"), &opt);
    av_dict_free(&opt);
    if (r < 0) { dm_log(L("Datenstrom nicht lesbar (%s)\n", "Stream not readable (%s)\n"), av_err2str(r)); goto done; }
    if ((r = avformat_find_stream_info(ifmt, NULL)) < 0) {
        dm_log(L("Spuren nicht erkennbar (%s)\n", "Tracks not recognised (%s)\n"), av_err2str(r));
        goto done;
    }

    /* ---- output */
    if (avformat_alloc_output_context2(&ofmt, NULL, "matroska", out) < 0) goto done;
    if (map_streams(ifmt, ofmt, pick.vts, pg[0].pgc, trk, &ntrk, tracks, verbose) < 0) goto done;

    char volid[33] = "";
    unsigned char setid[128];
    if (DVDUDFVolumeInfo(dvd, volid, sizeof volid, setid, sizeof setid) == 0 && volid[0])
        av_dict_set(&ofmt->metadata, "title", volid, 0);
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
    uint64_t npk = 0;
    dvd_writer w = { .ofmt = ofmt, .opkt = opkt, .vq = &vq, .io = &io };
    {
        AVRational fr = ifmt->streams[0]->avg_frame_rate;
        for (unsigned k = 0; k < ifmt->nb_streams; k++)
            if (ifmt->streams[k]->id == trk[0].id) fr = ifmt->streams[k]->avg_frame_rate;
        vq.dur = fr.num > 0 && fr.den > 0 ? av_rescale_q(1, av_inv_q(fr), TS90) : 3600;
    }
    unsigned cur = 0;

    while ((r = av_read_frame(ifmt, pkt)) >= 0) {
        if (dm_cancel) { dm_log(L("\nAbgebrochen\n", "\nCancelled\n")); goto done; }
        AVStream *ist = ifmt->streams[pkt->stream_index];
        dvd_track *t = track_for(trk, ntrk, ist->id);
        if (!t) { av_packet_unref(pkt); continue; }

        av_packet_rescale_ts(pkt, ist->time_base, TS90);
        unsigned ci = cell_for_packet(&io, pkt, &cur, t->last_cell, t->last_dts);
        t->last_cell = (int)ci;
        const cell_seg *c = &io.seg[ci];
        pkt->pts = to_title_time(pkt->pts, c);
        pkt->dts = to_title_time(pkt->dts, c);
        pkt->pos = -1;

        if (t == &trk[0]) {
            w.video_mpv = is_mpeg_video(ist->codecpar->codec_id);
            r = put(&w, t, pkt, 1);
        } else {
            r = put(&w, t, pkt, 0);
        }
        if (r < 0) { dm_log(L("\nSchreibfehler (%s)\n", "\nWrite error (%s)\n"), av_err2str(r)); goto done; }
        npk++;
        progress(io.bytes, total, t0, 0);
    }
    progress(io.bytes, total, t0, 1);

    if (dm_cancel) { dm_log(L("\nAbgebrochen\n", "\nCancelled\n")); goto done; }
    if (io.read_error) {
        dm_log(L("Lesefehler bei %.2f GB – Disc verschmutzt oder beschädigt?\n",
                 "Read error at %.2f GB – disc dirty or damaged?\n"),
               (double)io.bytes / 1e9);
        goto done;
    }
    if (vq_flush(&vq, AV_NOPTS_VALUE, ofmt, &trk[0], opkt) < 0) goto done;
    for (unsigned k = 0; k < ntrk; k++)
        if (trk[k].sm.dec && pcm_write(&trk[k].sm, NULL, ofmt, opkt) < 0) goto done;

    if (add_chapters(ofmt, &pick, pg, npg, &io) < 0) goto done;
    if ((r = av_write_trailer(ofmt)) < 0) {
        dm_log(L("MKV-Abschluss fehlgeschlagen (%s)\n", "Finishing the MKV failed (%s)\n"), av_err2str(r));
        goto done;
    }
    if (io.skipped)
        dm_log(L("Achtung: %" PRIu64 " defekte Sektoren (%.1f MB) übersprungen – an diesen Stellen hat die Datei Bild-/Tonfehler.\n",
                 "Warning: %" PRIu64 " bad sectors (%.1f MB) skipped – the file has picture/sound glitches there.\n"),
               io.skipped, (double)io.skipped * SECT / 1048576.0);
    if (verbose && (w.fixed || io.nav_fallback))
        dm_log(L("  %" PRIu64 " Pakete an Zellgrenzen angepasst, %u Zellen ohne NAV-Führung\n",
                 "  %" PRIu64 " packets adjusted at cell boundaries, %u cells without NAV guidance\n"),
               w.fixed, io.nav_fallback);
    dm_log(L("Fertig: %" PRIu64 " Pakete, %u Spuren, %u Kapitel\n",
             "Done: %" PRIu64 " packets, %u tracks, %u chapters\n"),
           npk, ofmt->nb_streams, ofmt->nb_chapters);
    rc = 0;

done:
    for (unsigned k = 0; k < vq.n; k++) av_packet_free(&vq.q[k]);
    for (unsigned k = 0; k < ntrk; k++) stream_map_free(&trk[k].sm);
    av_packet_free(&pkt);
    av_packet_free(&opkt);
    if (ofmt) {
        if (ofmt->pb) avio_closep(&ofmt->pb);
        avformat_free_context(ofmt);
    }
    if (rc && created) {
        remove_utf8(out);
        dm_log(L("Unvollständige Datei gelöscht: %s\n", "Incomplete file deleted: %s\n"), out);
    }
    avformat_close_input(&ifmt);
    if (avio) { av_freep(&avio->buffer); avio_context_free(&avio); }
    if (io.f) DVDCloseFile(io.f);
    free(io.buf);
    free(io.seg);
    free(pg);
    if (pick.vts) ifoClose(pick.vts);
    if (vmg) ifoClose(vmg);
    if (dvd) DVDClose(dvd);
    return rc;
}
