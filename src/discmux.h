/* DiscMux - DVD/Blu-ray to MKV
   SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DISCMUX_H
#define DISCMUX_H

#include <stdint.h>
#include <stdio.h>

#include "version.h"

typedef enum { SRC_NONE, SRC_BLURAY, SRC_DVD, SRC_IMAGE } source_kind;

/* path.c */
source_kind detect_source(const char *path_utf8, char *norm, size_t normsz);
int  path_exists_utf8(const char *path_utf8);
int  remove_utf8(const char *path_utf8);
char *utf16_to_utf8(const wchar_t *w);
wchar_t *utf8_to_utf16(const char *s);   /* malloc'd; NULL on error */

/* bd_info.c / dvd_info.c */
int bd_info(const char *path, int min_seconds, int verbose);
int dvd_info(const char *path, int min_seconds, int verbose);
void bd_print_lib_versions(void);
void dvd_print_lib_versions(void);

/* util.c */
void fmt_duration(char *buf, size_t sz, uint64_t seconds);
const char *lang_or_dash(const char *lang);

/* ---- messages, progress, cancel (util.c) ---------------------------------
   The CLI prints to stderr; the GUI installs hooks and runs saves on a worker
   thread. Messages of the saving code come in German or English. */
extern int dm_lang_en;
#define L(de, en) (dm_lang_en ? (en) : (de))

typedef void (*dm_log_fn)(const char *msg);
typedef void (*dm_progress_fn)(uint64_t done, uint64_t total, double mb_per_s, int final);
void dm_set_hooks(dm_log_fn log, dm_progress_fn progress);
void dm_log(const char *fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
extern dm_progress_fn dm_progress_hook;
extern volatile long dm_cancel;   /* set to 1 to stop a running save */
/* 1: unreadable sectors are skipped (logged, file gets glitches there)
   instead of aborting the save */
extern int dm_skip_errors;

/* Which tracks of a title to write: keep[i] for track i of the title's track
   list (see dm_scan); NULL = all. Video is always written. */
typedef struct {
    const unsigned char *keep;
    int                  n;
} dm_tracks;

static inline int dm_keep(const dm_tracks *t, int i)
{
    return !t || !t->keep || (i < t->n && t->keep[i]);
}

/* ---- disc scan (scan.c) for the GUI -------------------------------------- */
typedef enum { TRK_VIDEO, TRK_AUDIO, TRK_SUB } dm_track_kind;

typedef struct {
    dm_track_kind kind;
    char codec[24];        /* "AC3", "DTS-HD MA", "VobSub", "H.264" */
    char lang[4];          /* "deu", "en", "" */
    char detail[40];       /* "5.1", "1080p", "Kommentar", ... */
} dm_track;

typedef struct {
    int       no;          /* number for save: list number (BD) / title number (DVD) */
    int       playlist;    /* BD playlist, -1 for DVD */
    unsigned  seconds;
    unsigned  chapters;
    unsigned  angles;
    uint64_t  bytes;
    char      video[64];
    dm_track *trk;
    int       ntrk;
} dm_title;

typedef struct {
    source_kind kind;      /* SRC_BLURAY or SRC_DVD */
    char        path[780]; /* normalised source path */
    char        name[128];
    char        protection[160];
    int         locked;    /* encrypted and not decryptable */
    int         min_seconds;
    int         main_title;   /* index into titles, -1 if none */
    dm_title   *titles;
    int         ntitles;
} dm_disc;

/* 0 ok, 1 error (message through dm_log) */
int  dm_scan(const char *path, int min_seconds, dm_disc *out);
void dm_free(dm_disc *d);
/* title_no as dm_title.no */
int  dm_save(const dm_disc *d, int title_no, const dm_tracks *tracks, const char *out);

#endif
