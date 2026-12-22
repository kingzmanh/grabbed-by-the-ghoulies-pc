/* PC Setup for the port (names, release check: src/game_config.h)
 *
 * One self-contained exe (the PC runtime is embedded as resources). The player points it at their own copy of the
 * Xbox game - a disc image (.iso: XISO or full Redump image) or an already extracted game folder - and it builds the
 * PC version: checks it is the supported release, extracts the disc, writes the PC exe + runtime, shortcuts and an
 * uninstall entry. Nothing from the game itself is shipped in here.
 *
 *   Setup.exe                                    GUI
 *   Setup.exe /S /source <iso|folder> /dir <dir> [/nodesktop] [/nostartmenu]     silent install (exit code 0 = ok)
 *   Uninstall.exe /uninstall [/S] [/delsaves]    remove (run from the install folder; re-launches itself from %TEMP%)
 */
#define UNICODE
#define _UNICODE
#define COBJMACROS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <math.h>
#include "../game_config.h"

#define APP_NAME   GAME_NAME
#define EXE_NAME   GAME_NAME L".exe"
#define DLL_NAME   GAME_DLL
#define DEMOS_NAME DEMOS_DLL
#define INI_NAME   GAME_NAME L".ini"
#define UNINST_EXE L"Uninstall.exe"
#define UNINST_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\" GAME_REG_KEY
#define RES_EXE 101
#define RES_DLL 102
#define RES_DEMOS 103

/* the supported release (XBE_TITLE_ID / XBE_SIZE / XBE_TIMESTAMP in game_config.h): the only XBE build the runtime's address tables match */

#define SECT 2048ull

/* ------------------------------------------------------------------ small helpers */
static wchar_t g_self[MAX_PATH];
static int g_silent;
static volatile LONG g_cancel;
static HWND g_wnd;

static void path_join(wchar_t *out, const wchar_t *a, const wchar_t *b) { swprintf(out, MAX_PATH * 2, L"%s\\%s", a, b); }
static int file_exists(const wchar_t *p) { DWORD a = GetFileAttributesW(p); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
static int dir_exists(const wchar_t *p) { DWORD a = GetFileAttributesW(p); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
static void trim_path(wchar_t *p) {   /* strip quotes/spaces and a trailing backslash (not from "C:\") */
    wchar_t *s = p; while (*s == L' ' || *s == L'"') s++;
    memmove(p, s, (wcslen(s) + 1) * sizeof(wchar_t));
    size_t n = wcslen(p); while (n && (p[n - 1] == L' ' || p[n - 1] == L'"')) p[--n] = 0;
    while (n > 3 && p[n - 1] == L'\\') p[--n] = 0;
}
static int make_dirs(const wchar_t *p) { int r = SHCreateDirectoryExW(NULL, p, NULL); return r == ERROR_SUCCESS || r == ERROR_ALREADY_EXISTS || r == ERROR_FILE_EXISTS; }
static void fmt_gb(wchar_t *b, uint64_t v) { swprintf(b, 32, L"%.1f GB", v / 1073741824.0); }

/* status/progress go to the window (posted) or, in silent mode, to the parent console */
#define WM_APP_PROGRESS (WM_APP + 1)
#define WM_APP_STATUS   (WM_APP + 2)
#define WM_APP_DONE     (WM_APP + 3)
static void say(const wchar_t *fmt, ...) {
    wchar_t *b = (wchar_t *)LocalAlloc(LMEM_FIXED, 1024 * sizeof(wchar_t)); va_list a; va_start(a, fmt); vswprintf(b, 1024, fmt, a); va_end(a);
    if (g_silent) { HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE); char u[2048]; int n = WideCharToMultiByte(CP_UTF8, 0, b, -1, u, sizeof u - 2, NULL, NULL); if (n > 0 && h && h != INVALID_HANDLE_VALUE) { u[n - 1] = '\n'; DWORD w; WriteFile(h, u, n, &w, NULL); } LocalFree(b); }
    else if (!PostMessageW(g_wnd, WM_APP_STATUS, 0, (LPARAM)b)) LocalFree(b);
}
static void progress(uint64_t done, uint64_t total) {
    static int last = -1; int pm = total ? (int)(done * 1000 / total) : 0;
    if (pm != last) { last = pm; if (!g_silent) PostMessageW(g_wnd, WM_APP_PROGRESS, pm, 0); }
}

/* ------------------------------------------------------------------ game source: XDVDFS image or extracted folder */
typedef struct {
    int is_dir;
    wchar_t dir[MAX_PATH * 2];    /* folder holding default.xbe */
    HANDLE h; uint64_t base;      /* image + game partition offset */
    uint32_t root_sec, root_size;
} Src;

static int img_read(Src *s, uint64_t off, void *buf, DWORD n) {
    LARGE_INTEGER li; li.QuadPart = (LONGLONG)off; DWORD got = 0;
    return SetFilePointerEx(s->h, li, NULL, FILE_BEGIN) && ReadFile(s->h, buf, n, &got, NULL) && got == n;
}
static void src_close(Src *s) { if (s->h && s->h != INVALID_HANDLE_VALUE) CloseHandle(s->h); s->h = NULL; }

/* open: 0 ok, else a message id */
enum { SRC_OK, SRC_MISSING, SRC_NOT_XBOX, SRC_NO_XBE };
static int src_open(Src *s, const wchar_t *path) {
    memset(s, 0, sizeof *s);
    if (dir_exists(path)) {
        wchar_t p[MAX_PATH * 2];
        path_join(p, path, L"default.xbe");
        if (file_exists(p)) { s->is_dir = 1; wcscpy(s->dir, path); return SRC_OK; }
        path_join(p, path, L"disc\\default.xbe");
        if (file_exists(p)) { s->is_dir = 1; path_join(s->dir, path, L"disc"); return SRC_OK; }
        return SRC_NO_XBE;
    }
    if (!file_exists(path)) return SRC_MISSING;
    s->h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (s->h == INVALID_HANDLE_VALUE) { s->h = NULL; return SRC_MISSING; }
    static const uint64_t bases[] = { 0, 0x18300000ull, 0x2080000ull, 0xFD90000ull };   /* XISO, Redump XGD1/XGD3/XGD2 */
    for (int i = 0; i < 4; i++) {
        uint8_t h[28];
        if (img_read(s, bases[i] + 32 * SECT, h, 28) && !memcmp(h, "MICROSOFT*XBOX*MEDIA", 20)) {
            s->base = bases[i]; memcpy(&s->root_sec, h + 20, 4); memcpy(&s->root_size, h + 24, 4);
            if (s->root_size && s->root_size < (64u << 20)) return SRC_OK;
        }
    }
    src_close(s);
    return SRC_NOT_XBOX;
}

/* XDVDFS directory tables are binary trees of {u16 left, u16 right, u32 sector, u32 size, u8 attr, u8 namelen, name} */
typedef int (*EntryFn)(Src *s, const wchar_t *rel, uint32_t sec, uint32_t size, int is_dir, void *ctx);
static int walk_node(Src *s, const uint8_t *t, uint32_t tsize, uint32_t off, uint8_t *seen, const wchar_t *rel, EntryFn fn, void *ctx, int depth);
static int walk_dir(Src *s, uint32_t sec, uint32_t size, const wchar_t *rel, EntryFn fn, void *ctx, int depth) {
    if (!size || depth > 32) return 1;
    if (size > (64u << 20)) return 0;
    uint8_t *t = (uint8_t *)malloc(size), *seen = (uint8_t *)calloc(size / 4 + 1, 1);
    int ok = t && seen && img_read(s, s->base + (uint64_t)sec * SECT, t, size) && walk_node(s, t, size, 0, seen, rel, fn, ctx, depth);
    free(t); free(seen);
    return ok;
}
static int walk_node(Src *s, const uint8_t *t, uint32_t tsize, uint32_t off, uint8_t *seen, const wchar_t *rel, EntryFn fn, void *ctx, int depth) {
    while (1) {   /* loop on the right child, recurse on the left */
        uint32_t p = off * 4;
        if (p + 14 > tsize || seen[off]) return 1;
        seen[off] = 1;
        uint16_t l, r; uint32_t sec, size; memcpy(&l, t + p, 2); memcpy(&r, t + p + 2, 2); memcpy(&sec, t + p + 4, 4); memcpy(&size, t + p + 8, 4);
        if (l == 0xFFFF) return 1;   /* sector padding */
        uint8_t attr = t[p + 12], nl = t[p + 13];
        if (p + 14 + nl > tsize) return 0;
        if (l && !walk_node(s, t, tsize, l, seen, rel, fn, ctx, depth)) return 0;
        wchar_t name[256], sub[MAX_PATH * 2];
        int n = MultiByteToWideChar(1252, 0, (const char *)t + p + 14, nl, name, 255); name[n] = 0;
        if (!n || wcschr(name, L'\\') || wcschr(name, L'/') || !wcscmp(name, L"..") || !wcscmp(name, L".")) return 0;   /* never write outside the target */
        if (rel[0]) swprintf(sub, MAX_PATH * 2, L"%s\\%s", rel, name); else wcscpy(sub, name);
        int is_dir = (attr & 0x10) != 0;
        if (!fn(s, sub, sec, size, is_dir, ctx)) return 0;
        if (is_dir && !walk_dir(s, sec, size, sub, fn, ctx, depth + 1)) return 0;
        if (!r) return 1;
        off = r;
    }
}

/* folder sources: same callback, sec unused */
static int walk_folder(Src *s, const wchar_t *rel, EntryFn fn, void *ctx, int depth) {
    wchar_t pat[MAX_PATH * 2];
    if (rel[0]) swprintf(pat, MAX_PATH * 2, L"%s\\%s\\*", s->dir, rel); else swprintf(pat, MAX_PATH * 2, L"%s\\*", s->dir);
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 1;
    int ok = 1;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        wchar_t sub[MAX_PATH * 2];
        if (rel[0]) swprintf(sub, MAX_PATH * 2, L"%s\\%s", rel, fd.cFileName); else wcscpy(sub, fd.cFileName);
        int is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        uint64_t sz = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        if (!fn(s, sub, 0, (uint32_t)(sz > 0xFFFFFFFFu ? 0xFFFFFFFFu : sz), is_dir, ctx)) { ok = 0; break; }
        if (is_dir && depth < 32 && !walk_folder(s, sub, fn, ctx, depth + 1)) { ok = 0; break; }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}
static int src_walk(Src *s, EntryFn fn, void *ctx) { return s->is_dir ? walk_folder(s, L"", fn, ctx, 0) : walk_dir(s, s->root_sec, s->root_size, L"", fn, ctx, 0); }

/* ---- identify default.xbe */
typedef struct { uint32_t sec, size; int found; } XbeLoc;
static int find_xbe_cb(Src *s, const wchar_t *rel, uint32_t sec, uint32_t size, int is_dir, void *ctx) {
    XbeLoc *x = (XbeLoc *)ctx;
    if (!is_dir && !_wcsicmp(rel, L"default.xbe")) { x->sec = sec; x->size = size; x->found = 1; return 0; }   /* stop */
    return 1;
}
enum { ID_OK, ID_NO_XBE, ID_OTHER_GAME, ID_OTHER_VERSION };
static int src_identify(Src *s, wchar_t *title, size_t tn) {
    uint8_t hdr[0x3000]; DWORD n = 0;
    title[0] = 0;
    if (s->is_dir) {
        wchar_t p[MAX_PATH * 2]; path_join(p, s->dir, L"default.xbe");
        HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) return ID_NO_XBE;
        LARGE_INTEGER sz; GetFileSizeEx(h, &sz);
        ReadFile(h, hdr, sizeof hdr, &n, NULL); CloseHandle(h);
        if (n < 0x200 || memcmp(hdr, "XBEH", 4)) return ID_NO_XBE;
        if ((uint64_t)sz.QuadPart != XBE_SIZE) n |= 0x80000000u;
    } else {
        XbeLoc x = { 0 };
        walk_dir(s, s->root_sec, s->root_size, L"", find_xbe_cb, &x, 0);
        if (!x.found || x.size < 0x200) return ID_NO_XBE;
        n = x.size < sizeof hdr ? x.size : sizeof hdr;
        if (!img_read(s, s->base + (uint64_t)x.sec * SECT, hdr, n) || memcmp(hdr, "XBEH", 4)) return ID_NO_XBE;
        if (x.size != XBE_SIZE) n |= 0x80000000u;
    }
    int wrong_size = (n & 0x80000000u) != 0; n &= 0x7FFFFFFFu;
    uint32_t base, cert, stamp, tid; memcpy(&base, hdr + 0x104, 4); memcpy(&stamp, hdr + 0x114, 4); memcpy(&cert, hdr + 0x118, 4);
    cert -= base;
    if (cert + 0xB0 > n) return ID_NO_XBE;
    memcpy(&tid, hdr + cert + 8, 4);
    wchar_t t[41]; memcpy(t, hdr + cert + 12, 80); t[40] = 0; wcsncpy(title, t, tn - 1); title[tn - 1] = 0;
    if (tid != XBE_TITLE_ID) return ID_OTHER_GAME;
    if (wrong_size || stamp != XBE_TIMESTAMP) return ID_OTHER_VERSION;
    return ID_OK;
}

/* ---- size of everything to copy */
typedef struct { uint64_t bytes; uint32_t files; } Tot;
static int total_cb(Src *s, const wchar_t *rel, uint32_t sec, uint32_t size, int is_dir, void *ctx) {
    Tot *t = (Tot *)ctx; if (!is_dir) { t->bytes += size; t->files++; } return !g_cancel;
}

/* ---- copy */
typedef struct { wchar_t out[MAX_PATH]; uint64_t done, total; uint8_t *buf; int err; wchar_t errpath[MAX_PATH * 2]; } Copy;
#define CBUF (4u << 20)
static int copy_cb(Src *s, const wchar_t *rel, uint32_t sec, uint32_t size, int is_dir, void *ctx) {
    Copy *c = (Copy *)ctx;
    if (g_cancel) return 0;
    wchar_t dst[MAX_PATH * 2]; swprintf(dst, MAX_PATH * 2, L"%s\\%s", c->out, rel);
    if (is_dir) { if (!make_dirs(dst)) { c->err = 1; wcscpy(c->errpath, dst); return 0; } return 1; }
    WIN32_FILE_ATTRIBUTE_DATA fa;   /* already there with the right size (a re-run, or after a cancel): keep it */
    if (GetFileAttributesExW(dst, GetFileExInfoStandard, &fa) && !fa.nFileSizeHigh && fa.nFileSizeLow == size) { c->done += size; progress(c->done, c->total); return 1; }
    HANDLE in = NULL;
    if (s->is_dir) {
        wchar_t sp[MAX_PATH * 2]; swprintf(sp, MAX_PATH * 2, L"%s\\%s", s->dir, rel);
        in = CreateFileW(sp, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (in == INVALID_HANDLE_VALUE) { c->err = 2; wcscpy(c->errpath, sp); return 0; }
    }
    HANDLE out = CreateFileW(dst, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (out == INVALID_HANDLE_VALUE) { if (in) CloseHandle(in); c->err = 1; wcscpy(c->errpath, dst); return 0; }
    uint64_t pos = s->base + (uint64_t)sec * SECT; uint32_t left = size; int ok = 1;
    while (left && ok) {
        if (g_cancel) { ok = 0; break; }
        DWORD n = left < CBUF ? left : CBUF, got = 0, w = 0;
        if (in) ok = ReadFile(in, c->buf, n, &got, NULL) && got == n;
        else { ok = img_read(s, pos, c->buf, n); pos += n; }
        if (!ok) { c->err = 2; wcscpy(c->errpath, rel); break; }
        if (!WriteFile(out, c->buf, n, &w, NULL) || w != n) { ok = 0; c->err = 3; wcscpy(c->errpath, dst); break; }
        left -= n; c->done += n; progress(c->done, c->total);
    }
    CloseHandle(out); if (in) CloseHandle(in);
    if (!ok) DeleteFileW(dst);   /* no half files: a re-run would otherwise keep a short one only if sizes matched */
    return ok;
}

/* ------------------------------------------------------------------ embedded runtime */
static int write_resource(int id, const wchar_t *dst) {
    HRSRC r = FindResourceW(NULL, MAKEINTRESOURCEW(id), (LPCWSTR)RT_RCDATA);
    if (!r) return 0;
    HGLOBAL g = LoadResource(NULL, r); DWORD sz = SizeofResource(NULL, r); const void *p = LockResource(g);
    if (!p || !sz) return 0;
    HANDLE h = CreateFileW(dst, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    DWORD w = 0; BOOL ok = WriteFile(h, p, sz, &w, NULL) && w == sz; CloseHandle(h);
    return ok;
}

/* ------------------------------------------------------------------ game icon, from the player's own default.xbe
 * The title's save image ($$XSIMAGE section, else the title image $$XTIMAGE) is an XPR0 with one DXT texture.
 * It becomes the installed exe's icon (resources rewritten) and an .ico file for the shortcuts. */
#define ICON_FILE APP_NAME L".ico"
static void c565(uint16_t c, uint8_t o[3]) { int r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31; o[0] = (uint8_t)(r << 3 | r >> 2); o[1] = (uint8_t)(g << 2 | g >> 4); o[2] = (uint8_t)(b << 3 | b >> 2); }
static uint8_t *decode_xpr(const uint8_t *x, uint32_t n, int *pw, int *ph) {   /* -> RGBA, or NULL */
    if (n < 32 || memcmp(x, "XPR0", 4)) return NULL;
    uint32_t hdr, data_off, fmt; memcpy(&hdr, x + 8, 4); memcpy(&data_off, x + 16, 4); memcpy(&fmt, x + 24, 4);
    int f = (fmt >> 8) & 0xFF, kind = f == 0x0C ? 1 : f == 0x0E ? 3 : f == 0x0F ? 5 : 0;
    int w = 1 << ((fmt >> 20) & 15), h = 1 << ((fmt >> 24) & 15), bs = kind == 1 ? 8 : 16;
    if (!kind || w < 16 || h < 16 || w > 512 || h > 512) return NULL;
    const uint8_t *s = x + hdr + data_off;
    if ((uint64_t)hdr + data_off + (uint64_t)(w / 4) * (h / 4) * bs > n) return NULL;
    uint8_t *o = (uint8_t *)malloc((size_t)w * h * 4); if (!o) return NULL;
    for (int by = 0; by < h / 4; by++) for (int bx = 0; bx < w / 4; bx++) {
        const uint8_t *b = s + (by * (w / 4) + bx) * bs, *cb = kind == 1 ? b : b + 8;
        uint16_t c0, c1; uint32_t idx; memcpy(&c0, cb, 2); memcpy(&c1, cb + 2, 2); memcpy(&idx, cb + 4, 4);
        uint8_t col[4][4], p0[3], p1[3]; c565(c0, p0); c565(c1, p1);
        for (int k = 0; k < 3; k++) {
            col[0][k] = p0[k]; col[1][k] = p1[k];
            if (c0 > c1 || kind != 1) { col[2][k] = (uint8_t)((2 * p0[k] + p1[k]) / 3); col[3][k] = (uint8_t)((p0[k] + 2 * p1[k]) / 3); }
            else { col[2][k] = (uint8_t)((p0[k] + p1[k]) / 2); col[3][k] = 0; }
        }
        col[0][3] = col[1][3] = col[2][3] = 255; col[3][3] = (kind == 1 && c0 <= c1) ? 0 : 255;
        uint8_t av[8] = { 0 }; uint64_t abits = 0;
        if (kind == 5) {
            av[0] = b[0]; av[1] = b[1];
            if (b[0] > b[1]) for (int i = 1; i < 7; i++) av[i + 1] = (uint8_t)(((7 - i) * b[0] + i * b[1]) / 7);
            else { for (int i = 1; i < 5; i++) av[i + 1] = (uint8_t)(((5 - i) * b[0] + i * b[1]) / 5); av[6] = 0; av[7] = 255; }
            for (int i = 0; i < 6; i++) abits |= (uint64_t)b[2 + i] << (8 * i);
        }
        for (int i = 0; i < 16; i++) {
            int px = bx * 4 + i % 4, py = by * 4 + i / 4; uint8_t *d = o + ((size_t)py * w + px) * 4;
            const uint8_t *c = col[(idx >> (2 * i)) & 3];
            d[0] = c[0]; d[1] = c[1]; d[2] = c[2];
            d[3] = kind == 3 ? (uint8_t)(((b[i / 2] >> ((i & 1) * 4)) & 15) * 17) : kind == 5 ? av[(abits >> (3 * i)) & 7] : c[3];
        }
    }
    *pw = w; *ph = h; return o;
}
/* resample RGBA (premultiplied while filtering): bilinear when growing, box average when shrinking */
static void resample(const uint8_t *s, int sw, int sh, uint8_t *d, int dw, int dh) {
    for (int y = 0; y < dh; y++) for (int x = 0; x < dw; x++) {
        double acc[4] = { 0 }, wsum = 0;
        if (dw >= sw) {
            double fx = (x + 0.5) * sw / dw - 0.5, fy = (y + 0.5) * sh / dh - 0.5; int x0 = (int)floor(fx), y0 = (int)floor(fy); double ax = fx - x0, ay = fy - y0;
            for (int j = 0; j < 2; j++) for (int i = 0; i < 2; i++) {
                int sx = x0 + i < 0 ? 0 : x0 + i >= sw ? sw - 1 : x0 + i, sy = y0 + j < 0 ? 0 : y0 + j >= sh ? sh - 1 : y0 + j;
                double wgt = (i ? ax : 1 - ax) * (j ? ay : 1 - ay); const uint8_t *p = s + ((size_t)sy * sw + sx) * 4; double a = p[3] / 255.0;
                acc[0] += p[0] * a * wgt; acc[1] += p[1] * a * wgt; acc[2] += p[2] * a * wgt; acc[3] += p[3] * wgt; wsum += wgt;
            }
        } else {
            int x0 = x * sw / dw, x1 = (x + 1) * sw / dw, y0 = y * sh / dh, y1 = (y + 1) * sh / dh;
            for (int sy = y0; sy < y1; sy++) for (int sx = x0; sx < x1; sx++) {
                const uint8_t *p = s + ((size_t)sy * sw + sx) * 4; double a = p[3] / 255.0;
                acc[0] += p[0] * a; acc[1] += p[1] * a; acc[2] += p[2] * a; acc[3] += p[3]; wsum += 1;
            }
        }
        uint8_t *o = d + ((size_t)y * dw + x) * 4; double a = acc[3] / wsum;
        for (int k = 0; k < 3; k++) { double v = a > 0 ? acc[k] / wsum / (a / 255.0) : 0; o[k] = (uint8_t)(v > 255 ? 255 : v + 0.5); }
        o[3] = (uint8_t)(a + 0.5);
    }
}
/* one icon image as a 32-bit DIB (BITMAPINFOHEADER, bottom-up BGRA, empty AND mask) */
static uint8_t *icon_dib(const uint8_t *rgba, int n, DWORD *size) {
    DWORD mask = ((n + 31) / 32) * 4 * n, sz = 40 + n * n * 4 + mask;
    uint8_t *b = (uint8_t *)calloc(1, sz); if (!b) return NULL;
    BITMAPINFOHEADER bi = { 40, n, n * 2, 1, 32, BI_RGB, (DWORD)(n * n * 4 + mask) }; memcpy(b, &bi, 40);
    for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) {
        const uint8_t *s = rgba + ((size_t)y * n + x) * 4; uint8_t *d = b + 40 + ((size_t)(n - 1 - y) * n + x) * 4;
        d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3];
    }
    *size = sz; return b;
}
#pragma pack(push, 2)
typedef struct { BYTE w, h, colors, res; WORD planes, bpp; DWORD bytes; WORD id; } GrpEntry;
typedef struct { BYTE w, h, colors, res; WORD planes, bpp; DWORD bytes, offset; } IcoEntry;
#pragma pack(pop)
typedef struct { WORD id, lang; } ResId;
typedef struct { ResId r[64]; int n; WORD type; } ResList;
static BOOL CALLBACK res_lang_cb(HMODULE m, LPCWSTR type, LPCWSTR name, WORD lang, LONG_PTR p) {
    ResList *l = (ResList *)p; if (l->n < 64 && IS_INTRESOURCE(name)) { l->r[l->n].id = (WORD)(ULONG_PTR)name; l->r[l->n].lang = lang; l->n++; } return TRUE;
}
static BOOL CALLBACK res_name_cb(HMODULE m, LPCWSTR type, LPWSTR name, LONG_PTR p) { EnumResourceLanguagesW(m, type, name, res_lang_cb, p); return TRUE; }

static int apply_game_icon(const wchar_t *dir) {
    wchar_t p[MAX_PATH * 2]; path_join(p, dir, L"disc\\default.xbe");
    HANDLE f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER fs; GetFileSizeEx(f, &fs);
    if (fs.QuadPart < 0x1000 || fs.QuadPart > (64 << 20)) { CloseHandle(f); return 0; }
    uint32_t n = (uint32_t)fs.QuadPart; uint8_t *x = (uint8_t *)malloc(n); DWORD got = 0;
    int ok = x && ReadFile(f, x, n, &got, NULL) && got == n; CloseHandle(f);
    if (!ok || memcmp(x, "XBEH", 4)) { free(x); return 0; }
    uint32_t base, nsec, sh; memcpy(&base, x + 0x104, 4); memcpy(&nsec, x + 0x11C, 4); memcpy(&sh, x + 0x120, 4); sh -= base;
    uint8_t *rgba = NULL; int w = 0, h = 0;
    const char *want[2] = { "$$XSIMAGE", "$$XTIMAGE" };
    for (int k = 0; k < 2 && !rgba; k++)
        for (uint32_t i = 0; i < nsec && i < 256 && sh + (i + 1) * 56 <= n; i++) {
            uint32_t raw, rsize, name; memcpy(&raw, x + sh + i * 56 + 12, 4); memcpy(&rsize, x + sh + i * 56 + 16, 4); memcpy(&name, x + sh + i * 56 + 20, 4);
            name -= base;
            if (name + 10 > n || memcmp(x + name, want[k], strlen(want[k]) + 1) || (uint64_t)raw + rsize > n) continue;
            rgba = decode_xpr(x + raw, rsize, &w, &h); break;
        }
    free(x);
    if (!rgba) return 0;
    static const int sizes[] = { 256, 64, 48, 32, 24, 16 }; enum { NS = 6 };
    uint8_t *img[NS] = { 0 }; DWORD isz[NS] = { 0 };
    uint8_t *tmp = (uint8_t *)malloc(256 * 256 * 4);
    for (int i = 0; i < NS && tmp; i++) { resample(rgba, w, h, tmp, sizes[i], sizes[i]); img[i] = icon_dib(tmp, sizes[i], &isz[i]); }
    free(tmp); free(rgba);
    for (int i = 0; i < NS; i++) if (!img[i]) { for (int j = 0; j < NS; j++) free(img[j]); return 0; }

    /* .ico file (for the shortcuts and the installed-apps list) */
    wchar_t ico[MAX_PATH * 2]; path_join(ico, dir, ICON_FILE);
    HANDLE o = CreateFileW(ico, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    int wrote_ico = 0;
    if (o != INVALID_HANDLE_VALUE) {
        WORD hd[3] = { 0, 1, NS }; DWORD wr, off = 6 + NS * sizeof(IcoEntry); WriteFile(o, hd, 6, &wr, NULL);
        for (int i = 0; i < NS; i++) { IcoEntry e = { (BYTE)(sizes[i] & 255), (BYTE)(sizes[i] & 255), 0, 0, 1, 32, isz[i], off }; WriteFile(o, &e, sizeof e, &wr, NULL); off += isz[i]; }
        for (int i = 0; i < NS; i++) WriteFile(o, img[i], isz[i], &wr, NULL);
        CloseHandle(o); wrote_ico = 1;
    }
    /* the exe's own icon (window, taskbar, Explorer): replace RT_GROUP_ICON 1 and its RT_ICON images */
    wchar_t exe[MAX_PATH * 2]; path_join(exe, dir, EXE_NAME);
    ResList icons = { 0 }, groups = { 0 };
    HMODULE m = LoadLibraryExW(exe, NULL, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (m) { EnumResourceNamesW(m, RT_ICON, res_name_cb, (LONG_PTR)&icons); EnumResourceNamesW(m, RT_GROUP_ICON, res_name_cb, (LONG_PTR)&groups); FreeLibrary(m); }
    WORD lang = groups.n ? groups.r[0].lang : MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US);
    int upd = 0;
    HANDLE u = BeginUpdateResourceW(exe, FALSE);
    if (u) {
        for (int i = 0; i < icons.n; i++) UpdateResourceW(u, RT_ICON, MAKEINTRESOURCEW(icons.r[i].id), icons.r[i].lang, NULL, 0);
        for (int i = 0; i < groups.n; i++) UpdateResourceW(u, RT_GROUP_ICON, MAKEINTRESOURCEW(groups.r[i].id), groups.r[i].lang, NULL, 0);
        struct { WORD res, type, count; GrpEntry e[NS]; } grp = { 0, 1, NS };
        int good = 1;
        for (int i = 0; i < NS; i++) {
            GrpEntry e = { (BYTE)(sizes[i] & 255), (BYTE)(sizes[i] & 255), 0, 0, 1, 32, isz[i], (WORD)(i + 1) }; grp.e[i] = e;
            good &= UpdateResourceW(u, RT_ICON, MAKEINTRESOURCEW(i + 1), lang, img[i], isz[i]) != 0;
        }
        good &= UpdateResourceW(u, RT_GROUP_ICON, MAKEINTRESOURCEW(1), lang, &grp, sizeof grp) != 0;
        upd = EndUpdateResourceW(u, !good) && good;
    }
    for (int i = 0; i < NS; i++) free(img[i]);
    return (upd ? 1 : 0) | (wrote_ico ? 2 : 0);
}

static int make_shortcut(const wchar_t *lnk, const wchar_t *target, const wchar_t *workdir, const wchar_t *icon, const wchar_t *desc) {
    IShellLinkW *sl = NULL; IPersistFile *pf = NULL; int ok = 0;
    if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&sl))) return 0;
    IShellLinkW_SetPath(sl, target); IShellLinkW_SetWorkingDirectory(sl, workdir); IShellLinkW_SetIconLocation(sl, icon ? icon : target, 0);
    IShellLinkW_SetDescription(sl, desc);
    if (SUCCEEDED(IShellLinkW_QueryInterface(sl, &IID_IPersistFile, (void **)&pf))) { ok = SUCCEEDED(IPersistFile_Save(pf, lnk, TRUE)); IPersistFile_Release(pf); }
    IShellLinkW_Release(sl);
    return ok;
}
static void known_path(REFKNOWNFOLDERID id, const wchar_t *leaf, wchar_t *out, size_t n) {
    PWSTR p = NULL; out[0] = 0;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, NULL, &p))) { if (swprintf(out, n, L"%s\\%s", p, leaf) < 0) out[0] = 0; CoTaskMemFree(p); }
}

static uint64_t dir_size(const wchar_t *dir) {
    wchar_t pat[MAX_PATH * 2]; swprintf(pat, MAX_PATH * 2, L"%s\\*", dir);
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW(pat, &fd); uint64_t t = 0;
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { wchar_t sub[MAX_PATH * 2]; path_join(sub, dir, fd.cFileName); t += dir_size(sub); }
        else t += ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return t;
}

static void reg_set_sz(HKEY k, const wchar_t *name, const wchar_t *v) { RegSetValueExW(k, name, 0, REG_SZ, (const BYTE *)v, (DWORD)((wcslen(v) + 1) * sizeof(wchar_t))); }
static void reg_set_dw(HKEY k, const wchar_t *name, DWORD v) { RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE *)&v, 4); }

/* an install folder that already holds a good copy of the game files */
static int existing_disc_ok(const wchar_t *dir) {
    wchar_t d[MAX_PATH * 2]; path_join(d, dir, L"disc");
    Src s; if (src_open(&s, d) != SRC_OK) return 0;
    wchar_t t[64]; int r = src_identify(&s, t, 64); src_close(&s);
    return r == ID_OK;
}

/* ------------------------------------------------------------------ install */
typedef struct { wchar_t source[MAX_PATH], dir[MAX_PATH]; int desktop, startmenu; } Job;
static Job g_job;
static int g_result;   /* 0 = ok */

static int fail(const wchar_t *fmt, ...) {
    wchar_t b[1024]; va_list a; va_start(a, fmt); vswprintf(b, 1024, fmt, a); va_end(a);
    say(L"%s", b); g_result = 1; return 1;
}

static DWORD WINAPI install_thread(void *arg) {
    Job *j = &g_job; g_result = 0;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    trim_path(j->source); trim_path(j->dir);
    if (!j->dir[0]) { fail(L"Choose a folder to install to."); goto out; }
    if (PathIsRelativeW(j->dir)) { fail(L"Use a full install path (for example C:\\Games\\" GAME_NAME L")."); goto out; }

    int have_disc = existing_disc_ok(j->dir);
    Src s; memset(&s, 0, sizeof s); int use_src = j->source[0] != 0;
    if (!use_src && !have_disc) { fail(L"Choose your game: the Xbox disc image (.iso) or the extracted game folder."); goto out; }
    if (use_src) {
        int r = src_open(&s, j->source);
        if (r == SRC_MISSING) { fail(L"Can't open \"%s\".", j->source); goto out; }
        if (r == SRC_NOT_XBOX) { fail(L"That file isn't an Xbox disc image."); goto out; }
        if (r == SRC_NO_XBE) { fail(L"That folder doesn't contain the game (default.xbe is missing)."); goto out; }
        wchar_t title[64]; int id = src_identify(&s, title, 64);
        if (id == ID_NO_XBE) { src_close(&s); fail(L"The game's default.xbe could not be read from that copy."); goto out; }
        if (id == ID_OTHER_GAME) { src_close(&s); fail(L"That's \"%s\", not " GAME_NAME L".", title[0] ? title : L"another game"); goto out; }
        if (id == ID_OTHER_VERSION) { src_close(&s); fail(L"That's a different release of " GAME_NAME L". Only the " GAME_RELEASE L" version is supported."); goto out; }
        if (s.is_dir) {   /* picking the install's own disc folder: nothing to copy */
            wchar_t a[MAX_PATH], b[MAX_PATH * 2]; path_join(b, j->dir, L"disc");
            if (GetFullPathNameW(s.dir, MAX_PATH, a, NULL) && !_wcsicmp(a, b)) { use_src = 0; src_close(&s); }
        }
    }

    if (!make_dirs(j->dir)) { fail(L"Can't create the folder \"%s\". Pick another place (one you can write to).", j->dir); src_close(&s); goto out; }

    Tot tot = { 0 };
    if (use_src) {
        say(L"Checking the game files...");
        if (!src_walk(&s, total_cb, &tot) || !tot.files) { src_close(&s); if (g_cancel) fail(L"Cancelled."); else fail(L"The game files could not be read."); goto out; }
        wchar_t d[MAX_PATH * 2]; path_join(d, j->dir, L"disc");
        uint64_t have = dir_exists(d) ? dir_size(d) : 0, need = tot.bytes > have ? tot.bytes - have : 0;
        ULARGE_INTEGER freeb;
        if (GetDiskFreeSpaceExW(j->dir, &freeb, NULL, NULL) && freeb.QuadPart < need + (64ull << 20)) {
            wchar_t a[32], b[32]; fmt_gb(a, need + (64ull << 20)); fmt_gb(b, freeb.QuadPart);
            src_close(&s); fail(L"Not enough free space: needs %s, the drive has %s.", a, b); goto out;
        }
    }

    /* PC program files first: if the game is running they are locked, so stop before the long copy */
    wchar_t p[MAX_PATH * 2];
    say(L"Writing the PC version...");
    path_join(p, j->dir, EXE_NAME);
    if (!write_resource(RES_EXE, p)) { src_close(&s); fail(L"Can't write \"%s\". If the game is running, close it and try again.", p); goto out; }
    path_join(p, j->dir, DLL_NAME);
    if (!write_resource(RES_DLL, p)) { src_close(&s); fail(L"Can't write \"%s\". If the game is running, close it and try again.", p); goto out; }
    path_join(p, j->dir, DEMOS_NAME);
    if (!write_resource(RES_DEMOS, p)) { src_close(&s); fail(L"Can't write \"%s\". If the game is running, close it and try again.", p); goto out; }

    if (use_src) {
        Copy c; memset(&c, 0, sizeof c);
        path_join(c.out, j->dir, L"disc"); c.total = tot.bytes; c.buf = (uint8_t *)VirtualAlloc(NULL, CBUF, MEM_COMMIT, PAGE_READWRITE);
        wchar_t a[32]; fmt_gb(a, tot.bytes);
        say(L"Copying the game files (%u files, %s)...", tot.files, a);
        int ok = c.buf && make_dirs(c.out) && src_walk(&s, copy_cb, &c);
        if (c.buf) VirtualFree(c.buf, 0, MEM_RELEASE);
        src_close(&s);
        if (!ok) {
            if (g_cancel) fail(L"Cancelled. Run Setup again to continue where it stopped.");
            else if (c.err == 2) fail(L"Read error in the game copy at \"%s\". The image may be damaged.", c.errpath);
            else fail(L"Can't write \"%s\" (disk full or no permission?).", c.errpath);
            goto out;
        }
        progress(1, 1);
    }

    say(L"Adding the game icon...");
    {   /* the icon comes from the player's own default.xbe (the title's save image) */
        int r = apply_game_icon(j->dir);
        if (!(r & 1)) say(L"Note: the game icon could not be added to the program file (shortcuts still get it).");
        if (!r) say(L"Note: the game icon could not be read; the default icon is used.");
    }
    /* uninstaller = this setup */
    path_join(p, j->dir, UNINST_EXE);
    wchar_t self_full[MAX_PATH]; GetFullPathNameW(g_self, MAX_PATH, self_full, NULL);
    if (_wcsicmp(self_full, p)) CopyFileW(g_self, p, FALSE);

    wchar_t exe[MAX_PATH * 2], lnk[MAX_PATH * 2], ico[MAX_PATH * 2]; path_join(exe, j->dir, EXE_NAME); path_join(ico, j->dir, ICON_FILE);
    const wchar_t *icon = file_exists(ico) ? ico : exe;
    if (j->desktop) { known_path(&FOLDERID_Desktop, APP_NAME L".lnk", lnk, MAX_PATH * 2); if (lnk[0]) make_shortcut(lnk, exe, j->dir, icon, APP_NAME); }
    if (j->startmenu) { known_path(&FOLDERID_Programs, APP_NAME L".lnk", lnk, MAX_PATH * 2); if (lnk[0]) make_shortcut(lnk, exe, j->dir, icon, APP_NAME); }

    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, UNINST_KEY, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL) == ERROR_SUCCESS) {
        wchar_t u[MAX_PATH * 2 + 32]; path_join(p, j->dir, UNINST_EXE); swprintf(u, MAX_PATH * 2 + 32, L"\"%s\" /uninstall", p);
        reg_set_sz(k, L"DisplayName", APP_NAME L" (PC)"); reg_set_sz(k, L"DisplayIcon", icon); reg_set_sz(k, L"UninstallString", u);
        reg_set_sz(k, L"InstallLocation", j->dir); reg_set_sz(k, L"Publisher", GAME_NAME L" PC port"); reg_set_sz(k, L"DisplayVersion", L"1.1");
        reg_set_dw(k, L"NoModify", 1); reg_set_dw(k, L"NoRepair", 1); reg_set_dw(k, L"EstimatedSize", (DWORD)(dir_size(j->dir) >> 10));
        RegCloseKey(k);
    }
    say(L"Done! " GAME_NAME L" is installed in %s", j->dir);
out:
    CoUninitialize();
    if (!g_silent) PostMessageW(g_wnd, WM_APP_DONE, g_result, 0);
    return 0;
}

/* ------------------------------------------------------------------ uninstall */
static int delete_tree(const wchar_t *dir) {
    wchar_t pat[MAX_PATH * 2]; swprintf(pat, MAX_PATH * 2, L"%s\\*", dir);
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            wchar_t sub[MAX_PATH * 2]; path_join(sub, dir, fd.cFileName);
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) delete_tree(sub);
            else { SetFileAttributesW(sub, FILE_ATTRIBUTE_NORMAL); if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(sub); else DeleteFileW(sub); }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return RemoveDirectoryW(dir);
}
static void del_in(const wchar_t *dir, const wchar_t *leaf) { wchar_t p[MAX_PATH * 2]; path_join(p, dir, leaf); DeleteFileW(p); }

static int uninstall_run(const wchar_t *dir, int ask, int delsaves) {
    wchar_t exe[MAX_PATH * 2]; path_join(exe, dir, EXE_NAME);
    if (ask) {
        wchar_t m[MAX_PATH * 2 + 128]; swprintf(m, MAX_PATH * 2 + 128, L"Remove " APP_NAME L" (PC) from\n%s ?", dir);
        if (MessageBoxW(NULL, m, APP_NAME L" - Uninstall", MB_YESNO | MB_ICONQUESTION) != IDYES) return 1;
        int r = MessageBoxW(NULL, L"Also delete your saved games and settings?\n\nChoose No to keep them in the folder (a later install there picks them up).",
                            APP_NAME L" - Uninstall", MB_YESNOCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2);
        if (r == IDCANCEL) return 1;
        delsaves = r == IDYES;
    }
    /* the uninstaller that launched us (in the folder) needs a moment to exit */
    wchar_t un[MAX_PATH * 2]; path_join(un, dir, UNINST_EXE);
    for (int i = 0; i < 50 && file_exists(un) && !DeleteFileW(un); i++) Sleep(100);
    for (int i = 0; i < 50; i++) { if (!file_exists(exe) || DeleteFileW(exe)) break; if (i == 49 && ask) { MessageBoxW(NULL, L"The game seems to be running. Close it and run the uninstaller again.", APP_NAME, MB_ICONWARNING); return 2; } Sleep(100); }
    del_in(dir, DLL_NAME); del_in(dir, ICON_FILE); del_in(dir, L"ghoulies.log"); del_in(dir, DEMOS_NAME); del_in(dir, L"ghoulies_demos.log"); del_in(dir, L"audio_dump.wav");
    wchar_t p[MAX_PATH * 2];
    path_join(p, dir, L"disc"); delete_tree(p);
    path_join(p, dir, L"shots"); delete_tree(p);
    path_join(p, dir, L"shaders"); delete_tree(p);
    if (delsaves) { path_join(p, dir, L"hdd"); delete_tree(p); del_in(dir, INI_NAME); }
    RemoveDirectoryW(dir);   /* only if empty (saves kept, or the user's own files) */
    known_path(&FOLDERID_Desktop, APP_NAME L".lnk", p, MAX_PATH * 2); if (p[0]) DeleteFileW(p);
    known_path(&FOLDERID_Programs, APP_NAME L".lnk", p, MAX_PATH * 2); if (p[0]) DeleteFileW(p);
    RegDeleteKeyW(HKEY_CURRENT_USER, UNINST_KEY);
    if (ask) MessageBoxW(NULL, APP_NAME L" (PC) has been removed.", APP_NAME L" - Uninstall", MB_ICONINFORMATION);
    return 0;
}

static void self_delete_later(void) {   /* the temp copy removes itself once it has exited */
    wchar_t cmd[MAX_PATH * 3]; swprintf(cmd, MAX_PATH * 3, L"cmd.exe /c ping 127.0.0.1 -n 3 >nul & del /f /q \"%s\"", g_self);
    STARTUPINFOW si = { sizeof si }; PROCESS_INFORMATION pi;
    if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
}

/* ------------------------------------------------------------------ GUI */
enum { IDC_LOGO = 99, IDC_SRC = 100, IDC_SRC_ISO, IDC_SRC_DIR, IDC_DIR, IDC_DIR_BROWSE, IDC_DESKTOP, IDC_STARTMENU, IDC_INFO, IDC_PROGRESS, IDC_STATUS, IDC_GO, IDC_CLOSE };
static HFONT g_font, g_font_title, g_font_bold;
static HICON g_icon;
static int g_dpi = 96, g_busy, g_done_ok;
static HBRUSH g_white;
#define S(v) MulDiv((v), g_dpi, 96)

static HWND ctl(HWND p, const wchar_t *cls, const wchar_t *text, DWORD style, int x, int y, int w, int h, int id, HFONT f) {
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), p, (HMENU)(INT_PTR)id, NULL, NULL);
    SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
    return c;
}

static int pick(HWND w, int folder, wchar_t *out) {
    IFileOpenDialog *d = NULL; int ok = 0;
    if (FAILED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&d))) return 0;
    FILEOPENDIALOGOPTIONS o; IFileOpenDialog_GetOptions(d, &o);
    IFileOpenDialog_SetOptions(d, o | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | (folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST));
    if (!folder) {
        COMDLG_FILTERSPEC f[] = { { L"Xbox disc image (*.iso, *.xiso)", L"*.iso;*.xiso" }, { L"All files", L"*.*" } };
        IFileOpenDialog_SetFileTypes(d, 2, f);
        IFileOpenDialog_SetTitle(d, L"Choose your " GAME_NAME L" disc image");
    } else IFileOpenDialog_SetTitle(d, L"Choose a folder");
    if (SUCCEEDED(IFileOpenDialog_Show(d, w))) {
        IShellItem *it = NULL;
        if (SUCCEEDED(IFileOpenDialog_GetResult(d, &it))) {
            PWSTR p = NULL;
            if (SUCCEEDED(IShellItem_GetDisplayName(it, SIGDN_FILESYSPATH, &p))) { wcsncpy(out, p, MAX_PATH - 1); out[MAX_PATH - 1] = 0; CoTaskMemFree(p); ok = 1; }
            IShellItem_Release(it);
        }
    }
    IFileOpenDialog_Release(d);
    return ok;
}

/* live check of the two paths -> the info line and the button text */
static void refresh_info(HWND w) {
    if (g_busy) return;
    wchar_t src[MAX_PATH], dir[MAX_PATH], info[512] = L"";
    GetDlgItemTextW(w, IDC_SRC, src, MAX_PATH); GetDlgItemTextW(w, IDC_DIR, dir, MAX_PATH); trim_path(src); trim_path(dir);
    int have = dir[0] && existing_disc_ok(dir);
    if (src[0]) {
        Src s; int r = src_open(&s, src);
        if (r == SRC_MISSING) wcscpy(info, L"\u2716  Can't find that file or folder.");
        else if (r == SRC_NOT_XBOX) wcscpy(info, L"\u2716  That file isn't an Xbox disc image.");
        else if (r == SRC_NO_XBE) wcscpy(info, L"\u2716  No game in that folder (default.xbe is missing).");
        else {
            wchar_t t[64]; int id = src_identify(&s, t, 64);
            if (id == ID_OK) {
                Tot tot = { 0 }; src_walk(&s, total_cb, &tot); wchar_t a[32]; fmt_gb(a, tot.bytes);
                swprintf(info, 512, L"\u2714  " GAME_NAME L" (" GAME_RELEASE L") found: %u files, %s.", tot.files, a);
            } else if (id == ID_OTHER_GAME) swprintf(info, 512, L"\u2716  That's \"%s\", not " GAME_NAME L".", t[0] ? t : L"another game");
            else if (id == ID_OTHER_VERSION) wcscpy(info, L"\u2716  A different release of " GAME_NAME L": only the " GAME_RELEASE L" version is supported.");
            else wcscpy(info, L"\u2716  The game's default.xbe could not be read.");
            src_close(&s);
        }
    } else if (have) wcscpy(info, L"The game is already installed in that folder: leave the game box empty to only update the PC version.");
    else wcscpy(info, L"Choose your own copy of the game: the Xbox disc image (.iso) or the extracted game folder.");
    SetDlgItemTextW(w, IDC_INFO, info);
    SetDlgItemTextW(w, IDC_GO, have ? (src[0] ? L"Reinstall" : L"Update") : L"Install");
}

static void set_busy(HWND w, int b) {
    g_busy = b;
    int ids[] = { IDC_SRC, IDC_SRC_ISO, IDC_SRC_DIR, IDC_DIR, IDC_DIR_BROWSE, IDC_DESKTOP, IDC_STARTMENU, IDC_GO };
    for (int i = 0; i < 8; i++) EnableWindow(GetDlgItem(w, ids[i]), !b);
    SetDlgItemTextW(w, IDC_CLOSE, b ? L"Cancel" : L"Close");
}

static LRESULT CALLBACK wndproc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_CREATE: {
        g_wnd = w;
        HFONT f = g_font, fb = g_font_bold;
        ctl(w, L"STATIC", L"", SS_ICON, 20, 16, 48, 48, IDC_LOGO, f);
        SendDlgItemMessageW(w, IDC_LOGO, STM_SETICON, (WPARAM)g_icon, 0);
        ctl(w, L"STATIC", APP_NAME, 0, 84, 16, 456, 30, 0, g_font_title);
        ctl(w, L"STATIC", L"PC Setup: makes the PC version from your own copy of the Xbox game.", 0, 84, 48, 456, 20, 0, f);
        ctl(w, L"STATIC", L"1.  Your game", 0, 20, 88, 300, 20, 0, fb);
        HWND e = ctl(w, L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, 20, 110, 352, 26, IDC_SRC, f);
        SendMessageW(e, EM_SETCUEBANNER, TRUE, (LPARAM)L"Xbox disc image (.iso) or extracted game folder");
        ctl(w, L"BUTTON", L"Disc image...", BS_PUSHBUTTON | WS_TABSTOP, 378, 110, 84, 26, IDC_SRC_ISO, f);
        ctl(w, L"BUTTON", L"Folder...", BS_PUSHBUTTON | WS_TABSTOP, 466, 110, 74, 26, IDC_SRC_DIR, f);
        ctl(w, L"STATIC", L"2.  Install to", 0, 20, 150, 300, 20, 0, fb);
        ctl(w, L"EDIT", g_job.dir, WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, 20, 172, 442, 26, IDC_DIR, f);
        ctl(w, L"BUTTON", L"Browse...", BS_PUSHBUTTON | WS_TABSTOP, 466, 172, 74, 26, IDC_DIR_BROWSE, f);
        ctl(w, L"BUTTON", L"Desktop shortcut", BS_AUTOCHECKBOX | WS_TABSTOP, 20, 210, 170, 22, IDC_DESKTOP, f);
        ctl(w, L"BUTTON", L"Start menu shortcut", BS_AUTOCHECKBOX | WS_TABSTOP, 200, 210, 200, 22, IDC_STARTMENU, f);
        CheckDlgButton(w, IDC_DESKTOP, BST_CHECKED); CheckDlgButton(w, IDC_STARTMENU, BST_CHECKED);
        ctl(w, L"STATIC", L"", 0, 20, 242, 520, 40, IDC_INFO, f);
        ctl(w, PROGRESS_CLASSW, L"", PBS_SMOOTH, 20, 290, 520, 16, IDC_PROGRESS, f);
        SendDlgItemMessageW(w, IDC_PROGRESS, PBM_SETRANGE32, 0, 1000);
        ctl(w, L"STATIC", L"Needs about 2.7 GB of space. Saves and settings stay in the install folder.", SS_ENDELLIPSIS, 20, 312, 520, 20, IDC_STATUS, f);
        ctl(w, L"BUTTON", L"Install", BS_DEFPUSHBUTTON | WS_TABSTOP, 340, 346, 96, 30, IDC_GO, fb);
        ctl(w, L"BUTTON", L"Close", BS_PUSHBUTTON | WS_TABSTOP, 444, 346, 96, 30, IDC_CLOSE, f);
        refresh_info(w);
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wp; SetBkMode(dc, TRANSPARENT);
        if ((HWND)lp == GetDlgItem(w, IDC_INFO)) {
            wchar_t t[8]; GetWindowTextW((HWND)lp, t, 8);
            SetTextColor(dc, t[0] == 0x2716 ? RGB(190, 30, 30) : t[0] == 0x2714 ? RGB(20, 130, 40) : RGB(70, 70, 70));
        }
        return (LRESULT)g_white;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        wchar_t p[MAX_PATH];
        if ((id == IDC_SRC || id == IDC_DIR) && code == EN_CHANGE) { SetTimer(w, 1, 350, NULL); return 0; }
        if (id == IDC_SRC_ISO && pick(w, 0, p)) { SetDlgItemTextW(w, IDC_SRC, p); refresh_info(w); }
        if (id == IDC_SRC_DIR && pick(w, 1, p)) { SetDlgItemTextW(w, IDC_SRC, p); refresh_info(w); }
        if (id == IDC_DIR_BROWSE && pick(w, 1, p)) {
            /* picking a parent folder installs into a GAME_NAME folder inside it, unless it already is one */
            wchar_t q[MAX_PATH * 2]; const wchar_t *leaf = PathFindFileNameW(p);
            if (_wcsicmp(leaf, APP_NAME) && !existing_disc_ok(p)) { path_join(q, p, APP_NAME); SetDlgItemTextW(w, IDC_DIR, q); } else SetDlgItemTextW(w, IDC_DIR, p);
            refresh_info(w);
        }
        if (id == IDC_GO) {
            if (g_done_ok) {   /* "Play" */
                wchar_t exe[MAX_PATH * 2]; path_join(exe, g_job.dir, EXE_NAME);
                ShellExecuteW(w, L"open", exe, NULL, g_job.dir, SW_SHOWNORMAL); DestroyWindow(w); return 0;
            }
            GetDlgItemTextW(w, IDC_SRC, g_job.source, MAX_PATH); GetDlgItemTextW(w, IDC_DIR, g_job.dir, MAX_PATH);
            g_job.desktop = IsDlgButtonChecked(w, IDC_DESKTOP) == BST_CHECKED; g_job.startmenu = IsDlgButtonChecked(w, IDC_STARTMENU) == BST_CHECKED;
            g_cancel = 0; set_busy(w, 1); SendDlgItemMessageW(w, IDC_PROGRESS, PBM_SETPOS, 0, 0);
            HANDLE t = CreateThread(NULL, 0, install_thread, NULL, 0, NULL); if (t) CloseHandle(t);
        }
        if (id == IDC_CLOSE || id == IDCANCEL) {
            if (g_busy) { if (MessageBoxW(w, L"Stop the installation?", APP_NAME, MB_YESNO | MB_ICONQUESTION) == IDYES) InterlockedExchange(&g_cancel, 1); }
            else DestroyWindow(w);
        }
        return 0;
    }
    case WM_TIMER: KillTimer(w, 1); refresh_info(w); return 0;
    case WM_APP_PROGRESS: SendDlgItemMessageW(w, IDC_PROGRESS, PBM_SETPOS, wp, 0); return 0;
    case WM_APP_STATUS: SetDlgItemTextW(w, IDC_STATUS, (wchar_t *)lp); LocalFree((void *)lp); return 0;
    case WM_APP_DONE:
        set_busy(w, 0);
        if (wp == 0) {
            g_done_ok = 1; SetDlgItemTextW(w, IDC_GO, L"Play");
            SetDlgItemTextW(w, IDC_INFO, L"\u2714  All set. Use the desktop / Start menu shortcut to play. Settings are in the game window's menu bar.");
            int ids[] = { IDC_SRC, IDC_SRC_ISO, IDC_SRC_DIR, IDC_DIR, IDC_DIR_BROWSE, IDC_DESKTOP, IDC_STARTMENU };
            for (int i = 0; i < 7; i++) EnableWindow(GetDlgItem(w, ids[i]), FALSE);
        } else SendDlgItemMessageW(w, IDC_PROGRESS, PBM_SETPOS, 0, 0);
        return 0;
    case WM_CLOSE: if (g_busy) { SendMessageW(w, WM_COMMAND, IDC_CLOSE, 0); return 0; } break;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

/* ------------------------------------------------------------------ entry */
static const wchar_t *arg_after(int argc, wchar_t **argv, const wchar_t *k) { for (int i = 1; i + 1 < argc; i++) if (!_wcsicmp(argv[i], k)) return argv[i + 1]; return NULL; }
static int has_arg(int argc, wchar_t **argv, const wchar_t *k) { for (int i = 1; i < argc; i++) if (!_wcsicmp(argv[i], k)) return 1; return 0; }

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show) {
    GetModuleFileNameW(NULL, g_self, MAX_PATH);
    int argc = 0; wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    g_silent = has_arg(argc, argv, L"/S");
    if (g_silent) AttachConsole(ATTACH_PARENT_PROCESS);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    if (has_arg(argc, argv, L"/uninstall")) {
        /* from the install folder: run a temp copy so the folder (and this exe) can be removed */
        wchar_t dir[MAX_PATH]; wcscpy(dir, g_self); PathRemoveFileSpecW(dir);
        wchar_t tmp[MAX_PATH], cp[MAX_PATH * 2]; GetTempPathW(MAX_PATH, tmp); swprintf(cp, MAX_PATH * 2, L"%sUninstall_" GAME_REG_KEY L"_%lu.exe", tmp, GetCurrentProcessId());
        if (!CopyFileW(g_self, cp, FALSE)) return uninstall_run(dir, !g_silent, has_arg(argc, argv, L"/delsaves"));
        wchar_t cl[MAX_PATH * 3]; swprintf(cl, MAX_PATH * 3, L"\"%s\" /uninstall2 \"%s\"%s%s", cp, dir, g_silent ? L" /S" : L"", has_arg(argc, argv, L"/delsaves") ? L" /delsaves" : L"");
        STARTUPINFOW si = { sizeof si }; PROCESS_INFORMATION pi;
        if (!CreateProcessW(NULL, cl, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return uninstall_run(dir, !g_silent, has_arg(argc, argv, L"/delsaves"));
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        return 0;
    }
    if (has_arg(argc, argv, L"/uninstall2")) {
        const wchar_t *dir = arg_after(argc, argv, L"/uninstall2");
        int r = dir ? uninstall_run(dir, !g_silent, has_arg(argc, argv, L"/delsaves")) : 1;
        self_delete_later();
        return r;
    }

    /* default install folder: the previous install, else %USERPROFILE%\Games\<GAME_NAME> */
    HKEY k; DWORD sz = sizeof g_job.dir, type;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, UNINST_KEY, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        if (RegQueryValueExW(k, L"InstallLocation", NULL, &type, (BYTE *)g_job.dir, &sz) != ERROR_SUCCESS || type != REG_SZ) g_job.dir[0] = 0;
        RegCloseKey(k);
    }
    if (!g_job.dir[0]) known_path(&FOLDERID_Profile, L"Games\\" APP_NAME, g_job.dir, MAX_PATH);

    if (g_silent) {
        const wchar_t *s = arg_after(argc, argv, L"/source"), *d = arg_after(argc, argv, L"/dir");
        if (s) wcsncpy(g_job.source, s, MAX_PATH - 1);
        if (d) wcsncpy(g_job.dir, d, MAX_PATH - 1);
        g_job.desktop = !has_arg(argc, argv, L"/nodesktop"); g_job.startmenu = !has_arg(argc, argv, L"/nostartmenu");
        install_thread(NULL);
        return g_result;
    }

    INITCOMMONCONTROLSEX icc = { sizeof icc, ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES }; InitCommonControlsEx(&icc);
    HDC dc = GetDC(NULL); g_dpi = GetDeviceCaps(dc, LOGPIXELSY); ReleaseDC(NULL, dc);
    NONCLIENTMETRICSW ncm = { sizeof ncm }; SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
    g_font = CreateFontIndirectW(&ncm.lfMessageFont);
    LOGFONTW lf = ncm.lfMessageFont; lf.lfWeight = FW_SEMIBOLD; g_font_bold = CreateFontIndirectW(&lf);
    lf.lfHeight = -S(22); lf.lfWeight = FW_BOLD; g_font_title = CreateFontIndirectW(&lf);
    g_icon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, S(48), S(48), 0);
    g_white = (HBRUSH)GetStockObject(WHITE_BRUSH);

    WNDCLASSEXW wc = { sizeof wc }; wc.lpfnWndProc = wndproc; wc.hInstance = inst; wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = g_white; wc.lpszClassName = GAME_WNDCLASS L"Setup"; wc.hIcon = g_icon;
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    RegisterClassExW(&wc);
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r = { 0, 0, S(560), S(396) }; AdjustWindowRect(&r, style, FALSE);
    int ww = r.right - r.left, wh = r.bottom - r.top;
    const wchar_t *shot = arg_after(argc, argv, L"/snapshot");   /* dev check: draw the window off-screen into a .bmp, never shown */
    HWND w = CreateWindowExW(shot ? WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE : 0, wc.lpszClassName, APP_NAME L" - PC Setup", style,
                             shot ? -10000 : (GetSystemMetrics(SM_CXSCREEN) - ww) / 2, shot ? -10000 : (GetSystemMetrics(SM_CYSCREEN) - wh) / 2, ww, wh, NULL, NULL, inst, NULL);
    if (shot) {
        const wchar_t *src = arg_after(argc, argv, L"/source");
        const wchar_t *dst = arg_after(argc, argv, L"/dir");
        if (dst) SetDlgItemTextW(w, IDC_DIR, dst);
        if (src) SetDlgItemTextW(w, IDC_SRC, src);
        refresh_info(w);
        ShowWindow(w, SW_SHOWNOACTIVATE); UpdateWindow(w);
        MSG msg; DWORD t0 = GetTickCount(); while (GetTickCount() - t0 < 600) { while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&msg); Sleep(10); }
        HDC wdc = GetWindowDC(w), mdc = CreateCompatibleDC(wdc); HBITMAP bm = CreateCompatibleBitmap(wdc, ww, wh); SelectObject(mdc, bm);
        PrintWindow(w, mdc, 2 /* PW_RENDERFULLCONTENT */);
        BITMAPINFOHEADER bi = { sizeof bi, ww, wh, 1, 24, BI_RGB }; DWORD stride = (ww * 3 + 3) & ~3u, sz = stride * wh;
        uint8_t *px = (uint8_t *)malloc(sz); GetDIBits(mdc, bm, 0, wh, px, (BITMAPINFO *)&bi, DIB_RGB_COLORS);
        BITMAPFILEHEADER fh = { 0x4D42, sizeof fh + sizeof bi + sz, 0, 0, sizeof fh + sizeof bi };
        HANDLE f = CreateFileW(shot, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL); DWORD wr;
        if (f != INVALID_HANDLE_VALUE) { WriteFile(f, &fh, sizeof fh, &wr, NULL); WriteFile(f, &bi, sizeof bi, &wr, NULL); WriteFile(f, px, sz, &wr, NULL); CloseHandle(f); }
        return 0;
    }
    ShowWindow(w, show); UpdateWindow(w);
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) { if (!IsDialogMessageW(w, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); } }
    CoUninitialize();
    return 0;
}
