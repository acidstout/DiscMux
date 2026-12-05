/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "discmux.h"

#include <stdlib.h>
#include <string.h>
#include <windows.h>

char *utf16_to_utf8(const wchar_t *w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) return NULL;
    char *s = malloc((size_t)n);
    if (s) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}

static wchar_t *utf8_to_utf16(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t *w = malloc((size_t)n * sizeof(wchar_t));
    if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

static DWORD attrs_utf8(const char *path)
{
    wchar_t *w = utf8_to_utf16(path);
    if (!w) return INVALID_FILE_ATTRIBUTES;
    DWORD a = GetFileAttributesW(w);
    free(w);
    return a;
}

int path_exists_utf8(const char *path)
{
    return attrs_utf8(path) != INVALID_FILE_ATTRIBUTES;
}

int remove_utf8(const char *path)
{
    wchar_t *w = utf8_to_utf16(path);
    if (!w) return 0;
    BOOL ok = DeleteFileW(w);
    free(w);
    return ok != 0;
}

static int has_file(const char *dir, const char *rel)
{
    char buf[MAX_PATH * 3 + 64];
    int n = snprintf(buf, sizeof buf, "%s\\%s", dir, rel);
    if (n < 0 || (size_t)n >= sizeof buf) return 0;
    DWORD a = attrs_utf8(buf);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static void strip_trailing_sep(char *p)
{
    size_t n = strlen(p);
    while (n > 0 && (p[n - 1] == '\\' || p[n - 1] == '/')) p[--n] = 0;
}

static int ends_with_ci(const char *s, const char *suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && _stricmp(s + a - b, suffix) == 0;
}

/* Normalises the user's path and tells what it points at.
   "H:" / "H:\" -> "H:\"; a BDMV or VIDEO_TS folder -> its parent. */
source_kind detect_source(const char *in, char *norm, size_t normsz)
{
    if (!in || !*in || strlen(in) + 2 > normsz) return SRC_NONE;

    snprintf(norm, normsz, "%s", in);
    for (char *p = norm; *p; p++) if (*p == '/') *p = '\\';
    strip_trailing_sep(norm);

    if (ends_with_ci(norm, "\\BDMV") || ends_with_ci(norm, "\\VIDEO_TS"))
        *strrchr(norm, '\\') = 0;

    /* "dir" is the path without trailing separator, used to build child paths;
       a bare drive letter gets its root backslash back in "norm" */
    char dir[MAX_PATH * 3];
    snprintf(dir, sizeof dir, "%s", norm);
    if (strlen(norm) == 2 && norm[1] == ':') strcat(norm, "\\");

    DWORD a = attrs_utf8(norm);
    if (a == INVALID_FILE_ATTRIBUTES) return SRC_NONE;
    if (!(a & FILE_ATTRIBUTE_DIRECTORY)) return SRC_IMAGE;

    if (has_file(dir, "BDMV\\index.bdmv")) return SRC_BLURAY;
    if (has_file(dir, "VIDEO_TS\\VIDEO_TS.IFO")) return SRC_DVD;
    return SRC_NONE;
}
