/* Blu-ray: disc status and title list.
   SPDX-License-Identifier: GPL-3.0-or-later */
#include "bd_disc.h"

#include <libbluray/bluray-version.h>

void bd_print_lib_versions(void)
{
    int a, b, c;
    bd_get_version(&a, &b, &c);
    printf("libbluray   %d.%d.%d\n", a, b, c);
}

static const char *yesno(int v) { return v ? "ja" : "nein"; }

static void print_protection(const BLURAY_DISC_INFO *di)
{
    printf("AACS        ");
    if (!di->aacs_detected) puts("keins");
    else if (!di->libaacs_detected) puts("ja - libaacs.dll fehlt, Disc nicht lesbar");
    else if (di->aacs_handled) printf("ja - entschluesselt (MKB v%d)\n", di->aacs_mkbv);
    else printf("ja - nicht entschluesselt: %s\n", bd_aacs_error(di->aacs_error_code));

    printf("BD+         ");
    if (!di->bdplus_detected) puts("keins");
    else if (!di->libbdplus_detected) puts("ja - libbdplus.dll fehlt");
    else if (di->bdplus_handled) printf("ja - behandelt (Generation %d)\n", di->bdplus_gen);
    else puts("ja - libbdplus konnte nicht behandeln");
}

/* numbered as for 'save --tracks' */
static void print_streams(const char *kind, const BLURAY_STREAM_INFO *s, int n, int *num)
{
    for (int i = 0; i < n; i++) {
        printf("    %4d  %-8s %-12s", ++*num, kind, bd_codec_name(s[i].coding_type));
        if (s[i].lang[0]) printf(" %-3s", lang_or_dash((const char *)s[i].lang));
        if (s[i].format && s[i].coding_type < 0x80) printf(" %s", bd_video_format(s[i].format));
        printf("  (PID 0x%04x)\n", s[i].pid);
    }
}

/* Reads one aligned unit (32 source packets of 192 bytes) of a title and
   checks the TS sync byte of every packet. AACS leaves only the first 16
   bytes of a unit in clear, so encrypted data fails from packet 1 on.
   Returns packets with valid sync, or -1 on read error. */
static int bd_read_test(BLURAY *bd, uint32_t bd_idx)
{
    if (!bd_select_title(bd, bd_idx)) return -1;
    unsigned char buf[6144];
    int got = 0;
    while (got < (int)sizeof buf) {
        int n = bd_read(bd, buf + got, (int)sizeof buf - got);
        if (n <= 0) break;
        got += n;
    }
    if (got < (int)sizeof buf) return -1;
    int ok = 0;
    for (int k = 0; k < 32; k++) if (buf[k * 192 + 4] == 0x47) ok++;
    return ok;
}

/* Returns 0 on success, -1 if the path is no Blu-ray (prints nothing then),
   1 if it cannot be read or on other errors. */
int bd_info(const char *path, int min_seconds, int verbose)
{
    bd_disc d;
    int rc = bd_disc_open(&d, path, min_seconds, verbose);
    if (rc) return rc;
    const BLURAY_DISC_INFO *di = d.di;

    printf("Quelle      %s\n", path);
    printf("Typ         Blu-ray%s\n", di->content_exist_3D ? " (3D)" : "");
    if (di->disc_name && di->disc_name[0]) printf("Name        %s\n", di->disc_name);
    if (di->udf_volume_id && di->udf_volume_id[0]) printf("Volume      %s\n", di->udf_volume_id);
    print_protection(di);
    printf("Menue/BD-J  %s\n", yesno(di->bdj_detected));

    int main_title = bd_disc_find(&d, 0, -1);
    printf("\n%u Titel (>= %d s, ohne Duplikate), * = Haupttitel:\n\n", d.n, min_seconds);
    puts("   Nr  Playlist    Dauer  Kap  Clips  Video / Audio / Untertitel");

    for (unsigned i = 0; i < d.n; i++) {
        const BLURAY_TITLE_INFO *ti = d.t[i].ti;
        char dur[32];
        fmt_duration(dur, sizeof dur, ti->duration / 90000);
        const BLURAY_CLIP_INFO *c = ti->clip_count ? &ti->clips[0] : NULL;

        printf("  %c%2u  %05u.mpls %8s %4u %5u ", (int)i == main_title ? '*' : ' ',
               i + 1, ti->playlist, dur, ti->chapter_count, ti->clip_count);
        if (c) {
            printf(" %s %s / %u / %u",
                   c->video_stream_count ? bd_codec_name(c->video_streams[0].coding_type) : "-",
                   c->video_stream_count ? bd_video_format(c->video_streams[0].format) : "",
                   c->audio_stream_count, c->pg_stream_count);
            if (ti->angle_count > 1) printf("  [%u Winkel]", ti->angle_count);
        }
        if (d.t[i].dup_of_playlist) printf("  (Duplikat %05u ausgeblendet)", d.t[i].dup_of_playlist);
        putchar('\n');

        if (verbose && c) {
            int num = 0;
            print_streams("Video", c->video_streams, c->video_stream_count, &num);
            print_streams("Audio", c->audio_streams, c->audio_stream_count, &num);
            print_streams("Untert.", c->pg_streams, c->pg_stream_count, &num);
        }
    }

    rc = 0;
    if (d.locked) {
        puts("\nHinweis: Die Titel sind sichtbar, aber ohne Entschluesselung nicht sicherbar.");
        rc = 1;
    } else if (main_title >= 0) {
        int ok = bd_read_test(d.bd, d.t[main_title].bd_idx);
        if (ok < 0) printf("\nLesetest    Titel %d: Lesefehler\n", main_title + 1);
        else printf("\nLesetest    Titel %d: %d/32 Pakete mit gueltigem TS-Sync -> %s\n",
                    main_title + 1, ok, ok == 32 ? "lesbar" : "Daten noch verschluesselt");
        if (ok != 32) rc = 1;
    }

    bd_disc_close(&d);
    return rc;
}
