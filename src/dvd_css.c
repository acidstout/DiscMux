/* Is a DVD CSS-protected, and did libdvdcss decrypt it?
   libdvdread decrypts transparently, so its data alone cannot tell
   "protected and decrypted" from "not protected". Two independent sources:
   - a drive reports the protection type in its copyright descriptor;
   - sectors read straight from the VOB file (folder, drive) or the ISO,
     without libdvdread, still carry the CSS scrambling bits.
   Where raw sectors are scrambled, the same sectors read through libdvdread
   show whether the decryption worked.
   SPDX-License-Identifier: GPL-3.0-or-later */
#include "dvd_disc.h"

#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include <dvdread/dvd_udf.h>

#define SECT    DVD_VIDEO_LB_LEN
#define SAMPLE  32   /* sectors per sample, three samples per VOB */

/* A pack with an audio/video PES packet whose scrambling-control bits are
   set. Navigation and padding packs are never scrambled and are skipped
   (a padding pack is full of 0xff, which would look scrambled). */
static int is_scrambled(const uint8_t *s)
{
    if (s[0] || s[1] || s[2] != 1 || s[3] != 0xba) return 0;        /* MPEG-2 pack */
    if (s[14] || s[15] || s[16] != 1) return 0;                     /* PES start */
    uint8_t id = s[17];
    int av = id == 0xbd || (id >= 0xc0 && id <= 0xef);              /* private 1, audio, video */
    return av && (s[0x14] & 0x30);
}

static unsigned count_scrambled(const uint8_t *buf, unsigned n)
{
    unsigned c = 0;
    for (unsigned i = 0; i < n; i++) c += (unsigned)is_scrambled(buf + (size_t)i * SECT);
    return c;
}

/* ---- drive: copyright descriptor ------------------------------------------ */

/* 1 CSS/CPPM, 0 none, -1 not a drive or no answer */
static int drive_protection(const char *path)
{
    if (!path[0] || path[1] != ':' || (path[2] && (path[2] != '\\' || path[3]))) return -1;
    wchar_t root[4] = { (wchar_t)(unsigned char)path[0], L':', L'\\', 0 };
    if (GetDriveTypeW(root) != DRIVE_CDROM) return -1;
    wchar_t dev[8] = { L'\\', L'\\', L'.', L'\\', root[0], L':', 0 };
    HANDLE h = CreateFileW(dev, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    /* DVD_READ_STRUCTURE: offset(8) format(4) session(4) layer(1), padded to
       24 bytes; format 1 = copyright descriptor. Answer: 4-byte header,
       protection type, region mask. */
    uint8_t in[24] = { 0 }, out[8] = { 0 };
    in[8] = 1;
    DWORD got = 0;
    BOOL ok = DeviceIoControl(h, 0x00335140 /* IOCTL_DVD_READ_STRUCTURE */, in, sizeof in,
                              out, sizeof out, &got, NULL);
    CloseHandle(h);
    if (!ok || got < 5) return -1;
    return out[4] != 0;
}

/* ---- raw sectors ------------------------------------------------------------ */

typedef struct {
    HANDLE   h;
    uint64_t base;      /* byte offset of VTS_xx_1.VOB in the file */
    uint32_t sectors;   /* size of VTS_xx_1.VOB */
} raw_vob;

static HANDLE open_utf8(const char *path)
{
    wchar_t *w = utf8_to_utf16(path);
    if (!w) return INVALID_HANDLE_VALUE;
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    free(w);
    return h;
}

/* folder or drive: the VOB file itself; ISO: the VOB's place in the image */
static int raw_open(dvd_reader_t *dvd, const char *path, int is_dir, unsigned vts, raw_vob *r)
{
    memset(r, 0, sizeof *r);
    r->h = INVALID_HANDLE_VALUE;
    if (is_dir) {
        char p[MAX_PATH * 3 + 32];
        size_t n = strlen(path);
        int sep = n && (path[n - 1] == '\\' || path[n - 1] == '/');
        snprintf(p, sizeof p, "%s%sVIDEO_TS\\VTS_%02u_1.VOB", path, sep ? "" : "\\", vts);
        r->h = open_utf8(p);
        LARGE_INTEGER sz;
        if (r->h == INVALID_HANDLE_VALUE || !GetFileSizeEx(r->h, &sz)) return 0;
        r->sectors = (uint32_t)(sz.QuadPart / SECT);
    } else {
        char name[32];
        uint32_t size = 0;
        snprintf(name, sizeof name, "/VIDEO_TS/VTS_%02u_1.VOB", vts);
        uint32_t lba = UDFFindFile(dvd, name, &size);
        if (!lba || !size) return 0;
        r->h = open_utf8(path);
        if (r->h == INVALID_HANDLE_VALUE) return 0;
        r->base = (uint64_t)lba * SECT;
        r->sectors = size / SECT;
    }
    return r->sectors > 0;
}

static int raw_read(raw_vob *r, uint32_t at, uint32_t n, uint8_t *buf)
{
    LARGE_INTEGER pos = { .QuadPart = (LONGLONG)(r->base + (uint64_t)at * SECT) };
    DWORD got = 0;
    return SetFilePointerEx(r->h, pos, NULL, FILE_BEGIN) &&
           ReadFile(r->h, buf, n * SECT, &got, NULL) && got == n * SECT;
}

/* ---- check ------------------------------------------------------------------ */

void dvd_css_check(dvd_reader_t *dvd, const ifo_handle_t *vmg, const char *path, dvd_css *out)
{
    out->present = drive_protection(path);
    out->decrypted = -1;
    if (out->present == 0) return;   /* the drive says: no protection */

    DWORD attr = INVALID_FILE_ATTRIBUTES;
    wchar_t *wp = utf8_to_utf16(path);
    if (wp) { attr = GetFileAttributesW(wp); free(wp); }
    int is_dir = attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);

    unsigned nvts = vmg && vmg->vmgi_mat ? vmg->vmgi_mat->vmg_nr_of_title_sets : 0;
    if (nvts > 99) nvts = 99;
    uint8_t *raw = malloc((size_t)SAMPLE * SECT), *dec = malloc((size_t)SAMPLE * SECT);
    if (!raw || !dec) { free(raw); free(dec); return; }

    int raw_ok = 0;
    for (unsigned vts = 1; vts <= nvts; vts++) {
        raw_vob r;
        if (!raw_open(dvd, path, is_dir, vts, &r)) {
            if (r.h != INVALID_HANDLE_VALUE) CloseHandle(r.h);
            continue;
        }
        for (int k = 0; k < 3; k++) {
            uint32_t at = (uint32_t)((uint64_t)r.sectors * (unsigned)k / 3);
            uint32_t n = r.sectors - at < SAMPLE ? r.sectors - at : SAMPLE;
            if (!n || !raw_read(&r, at, n, raw)) continue;
            raw_ok = 1;
            if (!count_scrambled(raw, n)) continue;

            /* scrambled on the disc: are the same sectors clean via libdvdread? */
            out->present = 1;
            dvd_file_t *f = DVDOpenFile(dvd, (int)vts, DVD_READ_TITLE_VOBS);
            if (f) {
                if (DVDReadBlocks(f, (int)at, n, dec) == (ssize_t)n)
                    out->decrypted = count_scrambled(dec, n) == 0;
                DVDCloseFile(f);
            }
            CloseHandle(r.h);
            free(raw);
            free(dec);
            return;
        }
        CloseHandle(r.h);
    }

    if (raw_ok) {
        /* nothing scrambled in the samples. A drive that reports CSS anyway:
           what was read is clean, so it is readable. */
        if (out->present == 1) out->decrypted = 1;
        else out->present = 0;
    } else {
        /* no raw access: libdvdread data with set bits is undecrypted CSS */
        for (unsigned vts = 1; vts <= nvts; vts++) {
            dvd_file_t *f = DVDOpenFile(dvd, (int)vts, DVD_READ_TITLE_VOBS);
            if (!f) continue;
            ssize_t got = DVDReadBlocks(f, 0, SAMPLE, dec);
            DVDCloseFile(f);
            if (got <= 0) continue;
            if (count_scrambled(dec, (unsigned)got)) { out->present = 1; out->decrypted = 0; }
            else if (out->present == 1) out->decrypted = 1;
            break;
        }
    }
    free(raw);
    free(dec);
}

void dvd_css_describe(const dvd_css *c, const dvd_log_state *st, char *buf, size_t sz)
{
    if (c->present == 0)
        snprintf(buf, sz, "%s", L("CSS: keins", "CSS: none"));
    else if (c->present < 0)
        snprintf(buf, sz, "%s", L("CSS: unbekannt (Video-Sektoren nicht lesbar)",
                                  "CSS: unknown (video sectors not readable)"));
    else if (c->decrypted == 1)
        snprintf(buf, sz, "%s", L("CSS: ja – entschlüsselt (libdvdcss)", "CSS: yes – decrypted (libdvdcss)"));
    else if (c->decrypted == 0)
        snprintf(buf, sz, "%s (%s)", L("CSS: ja – NICHT entschlüsselt", "CSS: yes – NOT decrypted"),
                 st->css_missing ? L("libdvdcss-2.dll fehlt", "libdvdcss-2.dll missing")
                                 : L("libdvdcss scheiterte", "libdvdcss failed"));
    else
        snprintf(buf, sz, "%s", L("CSS: ja – Entschlüsselung nicht prüfbar",
                                  "CSS: yes – decryption could not be checked"));
}
