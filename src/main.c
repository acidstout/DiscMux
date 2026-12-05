/* DiscMux - DVD/Blu-ray to MKV
   SPDX-License-Identifier: GPL-3.0-or-later */
#include "bd_disc.h"
#include "dvd_disc.h"

#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>

static void usage(void)
{
    puts("DiscMux " DISCMUX_VERSION " - DVD/Blu-ray nach MKV (GPL-3.0-or-later)\n"
         "\n"
         "Benutzung:\n"
         "  discmux info [Optionen] <Laufwerk|Ordner|ISO>\n"
         "  discmux save [Optionen] <Laufwerk|Ordner|ISO> <Ziel.mkv>\n"
         "  discmux version\n"
         "\n"
         "Optionen:\n"
         "  --min <Sekunden>   kuerzere Titel ausblenden (Standard 120)\n"
         "  -v                 ausfuehrlich (alle Spuren, Bibliotheksmeldungen)\n"
         "  --title <Nr>       save: Titel-Nr aus 'info' (Standard: Haupttitel)\n"
         "  --playlist <Nr>    save: Titel ueber die Playlist-Nummer waehlen\n"
         "  --tracks <a,b,..>  save: nur diese Spuren (Nummern aus 'info -v'; Video immer)\n"
         "  --skip-errors      save: defekte Sektoren ueberspringen statt abzubrechen\n"
         "  -y                 save: vorhandene Zieldatei ueberschreiben");
}

/* "2,3,7" -> keep[1], keep[2], keep[6]; 0 on a bad list */
static int parse_tracks(const char *s, unsigned char *keep, int max, int *n)
{
    *n = 0;
    while (*s) {
        char *end;
        long v = strtol(s, &end, 10);
        if (end == s || v < 1 || v > max) return 0;
        keep[v - 1] = 1;
        if ((int)v > *n) *n = (int)v;
        s = end;
        if (*s == ',') s++;
        else if (*s) return 0;
    }
    return *n > 0;
}

static int cmd_save(int argc, char **argv)
{
    int min_seconds = 120, verbose = 0, title = 0, playlist = -1, force = 0;
    const char *src = NULL, *dst = NULL;
    unsigned char keep[64] = { 0 };
    dm_tracks sel = { keep, 0 }, *tracks = NULL;

    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--min") && i + 1 < argc) min_seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--title") && i + 1 < argc) title = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--playlist") && i + 1 < argc) playlist = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--tracks") && i + 1 < argc) {
            if (!parse_tracks(argv[++i], keep, (int)sizeof keep, &sel.n)) {
                fprintf(stderr, "--tracks: Liste wie 2,3,7 erwartet (Nummern aus 'info -v')\n");
                return 2;
            }
            tracks = &sel;
        }
        else if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "-y")) force = 1;
        else if (!strcmp(argv[i], "--skip-errors")) dm_skip_errors = 1;
        else if (!src) src = argv[i];
        else if (!dst) dst = argv[i];
        else { usage(); return 2; }
    }
    if (!src || !dst) { usage(); return 2; }

    if (!force && path_exists_utf8(dst)) {
        fprintf(stderr, "Ziel existiert schon: %s (mit -y ueberschreiben)\n", dst);
        return 1;
    }

    char norm[MAX_PATH * 3];
    int rc;
    switch (detect_source(src, norm, sizeof norm)) {
    case SRC_BLURAY:
        rc = bd_save(norm, dst, title, playlist, min_seconds, tracks, verbose);
        if (rc < 0) fprintf(stderr, "libbluray konnte die Blu-ray nicht oeffnen: %s\n", norm);
        return rc < 0 ? 1 : rc;
    case SRC_IMAGE:
        rc = bd_save(norm, dst, title, playlist, min_seconds, tracks, verbose);
        if (rc >= 0) return rc;
        /* not a Blu-ray image: try DVD */
        /* fall through */
    case SRC_DVD:
        if (playlist >= 0) {
            fprintf(stderr, "--playlist gibt es nur bei Blu-rays; bei DVDs --title verwenden\n");
            return 2;
        }
        return dvd_save(norm, dst, title, min_seconds, tracks, verbose);
    default:
        fprintf(stderr, "Keine DVD oder Blu-ray gefunden: %s\n", src);
        return 1;
    }
}

static void print_versions(void)
{
    printf("DiscMux     %s\n", DISCMUX_VERSION);
    bd_print_lib_versions();
    dvd_print_lib_versions();
    unsigned v = avformat_version();
    printf("libavformat %u.%u.%u\n", v >> 16, (v >> 8) & 0xff, v & 0xff);
    v = avcodec_version();
    printf("libavcodec  %u.%u.%u\n", v >> 16, (v >> 8) & 0xff, v & 0xff);
}

static int cmd_info(int argc, char **argv)
{
    int min_seconds = 120, verbose = 0;
    const char *path = NULL;

    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--min") && i + 1 < argc) min_seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!path) path = argv[i];
        else { usage(); return 2; }
    }
    if (!path) { usage(); return 2; }

    char norm[MAX_PATH * 3];
    int rc;
    switch (detect_source(path, norm, sizeof norm)) {
    case SRC_BLURAY:
        rc = bd_info(norm, min_seconds, verbose);
        if (rc < 0) fprintf(stderr, "libbluray konnte die Blu-ray nicht oeffnen: %s\n", norm);
        return rc < 0 ? 1 : rc;
    case SRC_DVD:
        return dvd_info(norm, min_seconds, verbose);
    case SRC_IMAGE:
        /* an ISO can be either; libbluray says clearly whether it found BDMV */
        rc = bd_info(norm, min_seconds, verbose);
        return rc >= 0 ? rc : dvd_info(norm, min_seconds, verbose);
    case SRC_NONE:
    default:
        fprintf(stderr, "Keine DVD oder Blu-ray gefunden: %s\n"
                        "(Laufwerk leer, oder kein VIDEO_TS/BDMV-Ordner)\n", path);
        return 1;
    }
}

int wmain(int argc, wchar_t **wargv)
{
    SetConsoleOutputCP(CP_UTF8);

    char **argv = calloc((size_t)argc + 1, sizeof *argv);
    if (!argv) return 1;
    int rc = 0;
    for (int i = 0; i < argc; i++)
        if (!(argv[i] = utf16_to_utf8(wargv[i]))) rc = 1;

    if (rc) fputs("Speicher voll\n", stderr);
    else if (argc < 2) { usage(); rc = 2; }
    else if (!strcmp(argv[1], "info")) rc = cmd_info(argc - 2, argv + 2);
    else if (!strcmp(argv[1], "save")) rc = cmd_save(argc - 2, argv + 2);
    else if (!strcmp(argv[1], "version")) { print_versions(); rc = 0; }
    else { usage(); rc = 2; }

    for (int i = 0; i < argc; i++) free(argv[i]);
    free(argv);
    return rc;
}
