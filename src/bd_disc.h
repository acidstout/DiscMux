/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef BD_DISC_H
#define BD_DISC_H

#include "discmux.h"

#include <libbluray/bluray.h>

typedef struct {
    uint32_t           bd_idx;          /* index for bd_select_title() */
    BLURAY_TITLE_INFO *ti;
    uint32_t           dup_of_playlist; /* a hidden duplicate, 0 if none */
} bd_title;

typedef struct {
    BLURAY                 *bd;
    const BLURAY_DISC_INFO *di;
    int                     locked;     /* encrypted and not decryptable */
    bd_title               *t;
    unsigned                n;
} bd_disc;

/* 0 ok, -1 not a Blu-ray (prints nothing), 1 other error */
int  bd_disc_open(bd_disc *d, const char *path, int min_seconds, int verbose);
void bd_disc_close(bd_disc *d);
/* index into d->t: by list number (1-based), by playlist number, or the
   longest title if both are unset (title_no <= 0, playlist < 0); -1 if none */
int  bd_disc_find(const bd_disc *d, int title_no, int playlist);

const char *bd_codec_name(uint8_t coding_type);
const char *bd_video_format(uint8_t format);
const char *bd_aacs_error(int code);

/* bd_save.c */
int bd_save(const char *path, const char *out, int title_no, int playlist,
            int min_seconds, const dm_tracks *tracks, int verbose);

#endif
