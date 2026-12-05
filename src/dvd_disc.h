/* DVD helpers shared by info and save.
   SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DISCMUX_DVD_DISC_H
#define DISCMUX_DVD_DISC_H

#include "discmux.h"

#include <dvdread/dvd_reader.h>
#include <dvdread/ifo_read.h>

/* libdvdread reports through its logger whether libdvdcss could be loaded */
typedef struct {
    int verbose;
    int css_missing;
    int css_loaded;
} dvd_log_state;

dvd_reader_t *dvd_open_logged(const char *path, dvd_log_state *st);

/* Playback time of a title: a title may span several program chains, each
   one is counted once. Returns seconds; *first gets the first PGC. */
int dvd_pgc_first_use(const ttu_t *ttu, unsigned p);
unsigned dvd_title_seconds(const ifo_handle_t *vts, const ttu_t *ttu, const pgc_t **first);

/* Number of still-scrambled sectors among the first 16 of a title set */
int dvd_count_scrambled(dvd_reader_t *dvd, int vts, int *read_ok);

/* Tracks of a title in the order of dm_tracks / dm_scan / 'info -v':
   [0] video, then the enabled audio streams, then the enabled subtitle
   streams (one per physical stream). */
#define DVD_MAX_TRK (1 + 8 + 32)
typedef struct {
    dm_track_kind kind;
    unsigned      k;      /* logical index in the VTS attribute table */
    unsigned      phys;   /* physical stream number */
} dvd_trk_ref;
int dvd_track_list(const ifo_handle_t *vts, const pgc_t *pgc, dvd_trk_ref out[DVD_MAX_TRK]);
void dvd_track_describe(const ifo_handle_t *vts, const dvd_trk_ref *r, dm_track *t);

int dvd_save(const char *path, const char *out, int title_no, int min_seconds,
             const dm_tracks *tracks, int verbose);

#endif
