/* Xbox texture formats, swizzle decoding and the texture cache (Xbox texture memory -> D3D9 textures). */
#include "d3d_internal.h"

enum Kind { K_ARGB8, K_XRGB8, K_RGB565, K_ARGB1555, K_XRGB1555, K_ARGB4444, K_L8, K_A8, K_AL8, K_A8L8, K_P8, K_V8U8,
            K_ABGR8, K_BGRA8, K_RGBA8, K_DXT1, K_DXT3, K_DXT5, K_L16, K_YUY2, K_UYVY, K_D24S8, K_D16, K_V16U16, K_R6G5B5,
            K_G8B8, K_R8B8, K_L6V5U5, K_UNKNOWN };
struct FmtDesc { int code; const char *name; int bpp; int swz; Kind kind; };
static const FmtDesc g_fmts[] = {
    { 0x00, "L8", 8, 1, K_L8 }, { 0x01, "AL8", 8, 1, K_AL8 }, { 0x02, "A1R5G5B5", 16, 1, K_ARGB1555 }, { 0x03, "X1R5G5B5", 16, 1, K_XRGB1555 },
    { 0x04, "A4R4G4B4", 16, 1, K_ARGB4444 }, { 0x05, "R5G6B5", 16, 1, K_RGB565 }, { 0x06, "A8R8G8B8", 32, 1, K_ARGB8 }, { 0x07, "X8R8G8B8", 32, 1, K_XRGB8 },
    { 0x0B, "P8", 8, 1, K_P8 }, { 0x0C, "DXT1", 4, 0, K_DXT1 }, { 0x0E, "DXT3", 8, 0, K_DXT3 }, { 0x0F, "DXT5", 8, 0, K_DXT5 },
    { 0x10, "LIN_A1R5G5B5", 16, 0, K_ARGB1555 }, { 0x11, "LIN_R5G6B5", 16, 0, K_RGB565 }, { 0x12, "LIN_A8R8G8B8", 32, 0, K_ARGB8 },
    { 0x13, "LIN_L8", 8, 0, K_L8 }, { 0x16, "LIN_R8B8", 16, 0, K_R8B8 }, { 0x17, "LIN_G8B8", 16, 0, K_G8B8 }, { 0x19, "A8", 8, 1, K_A8 },
    { 0x1A, "A8L8", 16, 1, K_A8L8 }, { 0x1B, "LIN_AL8", 8, 0, K_AL8 }, { 0x1C, "LIN_X1R5G5B5", 16, 0, K_XRGB1555 },
    { 0x1D, "LIN_A4R4G4B4", 16, 0, K_ARGB4444 }, { 0x1E, "LIN_X8R8G8B8", 32, 0, K_XRGB8 }, { 0x1F, "LIN_A8", 8, 0, K_A8 },
    { 0x20, "LIN_A8L8", 16, 0, K_A8L8 }, { 0x24, "YUY2", 16, 0, K_YUY2 }, { 0x25, "UYVY", 16, 0, K_UYVY }, { 0x27, "L6V5U5", 16, 1, K_L6V5U5 },
    { 0x28, "V8U8", 16, 1, K_V8U8 }, { 0x29, "R8B8", 16, 1, K_R8B8 }, { 0x2A, "D24S8", 32, 1, K_D24S8 }, { 0x2B, "F24S8", 32, 1, K_D24S8 },
    { 0x2C, "D16", 16, 1, K_D16 }, { 0x2D, "F16", 16, 1, K_D16 }, { 0x2E, "LIN_D24S8", 32, 0, K_D24S8 }, { 0x2F, "LIN_F24S8", 32, 0, K_D24S8 },
    { 0x30, "LIN_D16", 16, 0, K_D16 }, { 0x31, "LIN_F16", 16, 0, K_D16 }, { 0x32, "L16", 16, 1, K_L16 }, { 0x33, "V16U16", 32, 1, K_V16U16 },
    { 0x35, "LIN_L16", 16, 0, K_L16 }, { 0x36, "LIN_V16U16", 32, 0, K_V16U16 }, { 0x37, "LIN_L6V5U5", 16, 0, K_L6V5U5 },
    { 0x38, "R6G5B5", 16, 1, K_R6G5B5 }, { 0x39, "G8B8", 16, 1, K_G8B8 }, { 0x3A, "A8B8G8R8", 32, 1, K_ABGR8 },
    { 0x3B, "B8G8R8A8", 32, 1, K_BGRA8 }, { 0x3C, "R8G8B8A8", 32, 1, K_RGBA8 }, { 0x3F, "LIN_A8B8G8R8", 32, 0, K_ABGR8 },
    { 0x40, "LIN_B8G8R8A8", 32, 0, K_BGRA8 }, { 0x41, "LIN_R8G8B8A8", 32, 0, K_RGBA8 },
};
static const FmtDesc *fmt_desc(int code) {
    for (auto &f : g_fmts) if (f.code == code) return &f;
    return nullptr;
}
const char *xfmt_name(int f) { const FmtDesc *d = fmt_desc(f); return d ? d->name : "?"; }

bool xtex_info(DWORD Format, DWORD Size, TexInfo *ti) {
    memset(ti, 0, sizeof(*ti));
    ti->fmt = XFMT_FORMAT(Format);
    const FmtDesc *fd = fmt_desc(ti->fmt);
    if (!fd) return false;
    ti->bpp = fd->bpp;
    ti->compressed = (fd->kind == K_DXT1 || fd->kind == K_DXT3 || fd->kind == K_DXT5);
    ti->cube = XFMT_CUBEMAP(Format);
    if (Size) {
        ti->w = (Size & 0xFFF) + 1; ti->h = ((Size >> 12) & 0xFFF) + 1; ti->pitch = ((Size >> 24) + 1) * 64;
        ti->d = 1; ti->levels = 1; ti->linear = 1;
    } else {
        ti->w = 1u << XFMT_USIZE(Format); ti->h = 1u << XFMT_VSIZE(Format);
        ti->d = XFMT_DIM(Format) == 3 ? 1u << XFMT_PSIZE(Format) : 1;
        ti->levels = XFMT_LEVELS(Format); if (!ti->levels) ti->levels = 1;
        ti->linear = !fd->swz && !ti->compressed;
        ti->pitch = ti->w * fd->bpp / 8;
    }
    ti->d3dfmt = fd->kind == K_DXT1 ? D3DFMT_DXT1 : fd->kind == K_DXT3 ? D3DFMT_DXT3 : fd->kind == K_DXT5 ? D3DFMT_DXT5 : D3DFMT_A8R8G8B8;
    return true;
}

UINT xtex_level_size(const TexInfo &ti, UINT l) {
    UINT w = ti.w >> l, h = ti.h >> l, d = ti.d >> l; if (!w) w = 1; if (!h) h = 1; if (!d) d = 1;
    if (ti.compressed) return ((w + 3) / 4) * ((h + 3) / 4) * (ti.bpp == 4 ? 8 : 16) * d;
    if (ti.linear) return ti.pitch * h;
    return w * h * d * ti.bpp / 8;
}
UINT xtex_level_offset(const TexInfo &ti, UINT level, UINT face) {
    UINT off = 0;
    for (UINT l = 0; l < level; l++) off += xtex_level_size(ti, l);
    if (face) {
        UINT fsz = 0; for (UINT l = 0; l < ti.levels; l++) fsz += xtex_level_size(ti, l);
        fsz = (fsz + 127) & ~127u;
        off += fsz * face;
    }
    return off;
}

/* ---- swizzle ---- */
static void swz_tables(UINT w, UINT h, std::vector<UINT> &xo, std::vector<UINT> &yo) {
    xo.assign(w, 0); yo.assign(h, 0);
    for (UINT x = 0; x < w; x++) { UINT bit = 0, o = 0; for (UINT i = 1; i < w || i < h; i <<= 1) { if (i < w) { if (x & i) o |= 1u << bit; bit++; } if (i < h) bit++; } xo[x] = o; }
    for (UINT y = 0; y < h; y++) { UINT bit = 0, o = 0; for (UINT i = 1; i < w || i < h; i <<= 1) { if (i < w) bit++; if (i < h) { if (y & i) o |= 1u << bit; bit++; } } yo[y] = o; }
}

static inline uint32_t c5(uint32_t v) { return (v << 3) | (v >> 2); }
static inline uint32_t c6(uint32_t v) { return (v << 2) | (v >> 4); }
static inline uint32_t c4(uint32_t v) { return (v << 4) | v; }
static inline uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

static uint32_t texel_argb(Kind k, const uint8_t *p) {
    switch (k) {
    case K_ARGB8: return *(const uint32_t *)p;
    case K_XRGB8: return *(const uint32_t *)p | 0xFF000000;
    case K_RGB565: { uint32_t v = *(const uint16_t *)p; return 0xFF000000 | (c5(v >> 11) << 16) | (c6((v >> 5) & 63) << 8) | c5(v & 31); }
    case K_ARGB1555: { uint32_t v = *(const uint16_t *)p; return ((v & 0x8000) ? 0xFF000000 : 0) | (c5((v >> 10) & 31) << 16) | (c5((v >> 5) & 31) << 8) | c5(v & 31); }
    case K_XRGB1555: { uint32_t v = *(const uint16_t *)p; return 0xFF000000 | (c5((v >> 10) & 31) << 16) | (c5((v >> 5) & 31) << 8) | c5(v & 31); }
    case K_ARGB4444: { uint32_t v = *(const uint16_t *)p; return (c4(v >> 12) << 24) | (c4((v >> 8) & 15) << 16) | (c4((v >> 4) & 15) << 8) | c4(v & 15); }
    case K_L8: { uint32_t l = p[0]; return 0xFF000000 | (l << 16) | (l << 8) | l; }
    case K_A8: return (uint32_t)p[0] << 24;
    case K_AL8: { uint32_t l = p[0]; return (l << 24) | (l << 16) | (l << 8) | l; }
    case K_A8L8: { uint32_t l = p[0], a = p[1]; return (a << 24) | (l << 16) | (l << 8) | l; }
    case K_L16: { uint32_t l = p[1]; return 0xFF000000 | (l << 16) | (l << 8) | l; }
    case K_V8U8: return 0xFF000000 | ((uint32_t)(uint8_t)(p[1] + 128) << 8) | (uint8_t)(p[0] + 128) << 16;
    case K_ABGR8: return (p[3] << 24) | (p[0] << 16) | (p[1] << 8) | p[2];
    case K_BGRA8: return (p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
    case K_RGBA8: return (p[0] << 24) | (p[3] << 16) | (p[2] << 8) | p[1];
    case K_D24S8: { uint32_t d = *(const uint32_t *)p >> 24; return 0xFF000000 | (d << 16) | (d << 8) | d; }
    case K_D16: { uint32_t d = p[1]; return 0xFF000000 | (d << 16) | (d << 8) | d; }
    case K_G8B8: return 0xFF000000 | (p[1] << 8) | p[0];
    case K_R8B8: return 0xFF000000 | (p[1] << 16) | p[0];
    case K_R6G5B5: { uint32_t v = *(const uint16_t *)p; return 0xFF000000 | (c6(v >> 10) << 16) | (c5((v >> 5) & 31) << 8) | c5(v & 31); }
    default: return 0xFFFF00FF;
    }
}

static void yuv_to_argb(int y, int u, int v, uint32_t *o) {
    int c = y - 16, d = u - 128, e = v - 128;
    *o = 0xFF000000 | (clamp8((298 * c + 409 * e + 128) >> 8) << 16) | (clamp8((298 * c - 100 * d - 208 * e + 128) >> 8) << 8) | clamp8((298 * c + 516 * d + 128) >> 8);
}

/* DXT1/3/5 -> ARGB8888 (used when D3D9 cannot take the compressed texture, e.g. 256x2) */
static void rgb565_to(uint16_t c, int *r, int *g, int *b) { *r = c5(c >> 11); *g = c6((c >> 5) & 63); *b = c5(c & 31); }
static void decode_dxt(Kind k, const uint8_t *src, UINT w, UINT h, uint8_t *dst, UINT dpitch) {
    UINT bw = (w + 3) / 4, bh = (h + 3) / 4, bs = k == K_DXT1 ? 8 : 16;
    for (UINT by = 0; by < bh; by++) for (UINT bx = 0; bx < bw; bx++) {
        const uint8_t *b = src + (by * bw + bx) * bs;
        const uint8_t *cb = k == K_DXT1 ? b : b + 8;
        uint16_t c0 = cb[0] | (cb[1] << 8), c1 = cb[2] | (cb[3] << 8);
        int r[4], g[4], bl[4], a[4] = { 255, 255, 255, 255 };
        rgb565_to(c0, &r[0], &g[0], &bl[0]); rgb565_to(c1, &r[1], &g[1], &bl[1]);
        if (c0 > c1 || k != K_DXT1) {
            r[2] = (2 * r[0] + r[1]) / 3; g[2] = (2 * g[0] + g[1]) / 3; bl[2] = (2 * bl[0] + bl[1]) / 3;
            r[3] = (r[0] + 2 * r[1]) / 3; g[3] = (g[0] + 2 * g[1]) / 3; bl[3] = (bl[0] + 2 * bl[1]) / 3;
        } else {
            r[2] = (r[0] + r[1]) / 2; g[2] = (g[0] + g[1]) / 2; bl[2] = (bl[0] + bl[1]) / 2; r[3] = g[3] = bl[3] = 0; a[3] = 0;
        }
        uint32_t idx = cb[4] | (cb[5] << 8) | (cb[6] << 16) | ((uint32_t)cb[7] << 24);
        uint8_t al[16];
        if (k == K_DXT3) for (int i = 0; i < 16; i++) al[i] = (uint8_t)c4((b[i / 2] >> ((i & 1) * 4)) & 15);
        else if (k == K_DXT5) {
            int a0 = b[0], a1 = b[1], av[8]; av[0] = a0; av[1] = a1;
            if (a0 > a1) for (int i = 1; i < 7; i++) av[i + 1] = ((7 - i) * a0 + i * a1) / 7;
            else { for (int i = 1; i < 5; i++) av[i + 1] = ((5 - i) * a0 + i * a1) / 5; av[6] = 0; av[7] = 255; }
            uint64_t bits = 0; for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
            for (int i = 0; i < 16; i++) al[i] = (uint8_t)av[(bits >> (3 * i)) & 7];
        }
        for (int py = 0; py < 4; py++) for (int px = 0; px < 4; px++) {
            UINT x = bx * 4 + px, y = by * 4 + py; if (x >= w || y >= h) continue;
            int i = py * 4 + px, ci = (idx >> (2 * i)) & 3;
            int aa = k == K_DXT1 ? a[ci] : al[i];
            ((uint32_t *)(dst + y * dpitch))[x] = ((uint32_t)aa << 24) | (r[ci] << 16) | (g[ci] << 8) | bl[ci];
        }
    }
}

/* decode one 2D level (or slice) into ARGB8888 rows */
static void decode_level(const FmtDesc *fd, const TexInfo &ti, const uint8_t *src, UINT w, UINT h, uint8_t *dst, UINT dpitch) {
    UINT bpp = fd->bpp / 8;
    if (fd->kind == K_YUY2 || fd->kind == K_UYVY) {
        for (UINT y = 0; y < h; y++) {
            const uint8_t *s = src + y * ti.pitch; uint32_t *o = (uint32_t *)(dst + y * dpitch);
            for (UINT x = 0; x + 1 < w; x += 2, s += 4) {
                int y0, y1, u, v;
                if (fd->kind == K_YUY2) { y0 = s[0]; u = s[1]; y1 = s[2]; v = s[3]; } else { u = s[0]; y0 = s[1]; v = s[2]; y1 = s[3]; }
                yuv_to_argb(y0, u, v, o + x); yuv_to_argb(y1, u, v, o + x + 1);
            }
        }
        return;
    }
    if (!fd->swz) {
        UINT sp = ti.linear ? ti.pitch : w * bpp;
        for (UINT y = 0; y < h; y++) {
            const uint8_t *s = src + y * sp; uint32_t *o = (uint32_t *)(dst + y * dpitch);
            for (UINT x = 0; x < w; x++) o[x] = texel_argb(fd->kind, s + x * bpp);
        }
        return;
    }
    std::vector<UINT> xo, yo; swz_tables(w, h, xo, yo);
    for (UINT y = 0; y < h; y++) {
        uint32_t *o = (uint32_t *)(dst + y * dpitch);
        for (UINT x = 0; x < w; x++) o[x] = texel_argb(fd->kind, src + (xo[x] | yo[y]) * bpp);
    }
}

/* ---- cache ---- */
struct TexEntry { IDirect3DBaseTexture9 *tex; uint64_t hash; UINT frame_checked; UINT bytes; int dirty; };
static std::unordered_map<uint64_t, TexEntry> g_tex;
static UINT g_frame = 1;
static std::vector<RTEntry> *g_rts_ext;

static uint64_t hash_mem(const uint8_t *p, UINT n) {
    uint64_t h = 1469598103934665603ull;
    const uint32_t *d = (const uint32_t *)p; UINT nd = n / 4;
    if (nd <= 2048) { for (UINT i = 0; i < nd; i++) { h ^= d[i]; h *= 1099511628211ull; } }
    else { UINT step = nd / 1024; for (UINT i = 0; i < nd; i += step) { h ^= d[i]; h *= 1099511628211ull; } for (UINT i = nd - 64; i < nd; i++) { h ^= d[i]; h *= 1099511628211ull; } }
    return h;
}

/* Memory is shared on the Xbox: a title can lock a texture it has rendered to, and what it writes there (text, for
 * example) shows up in the picture. The lock copies the rendered picture to title memory and notes its hash; when the
 * target is used again and its memory has changed since, the memory goes back to the GPU copy. */
static uint64_t hash_all(const uint8_t *p, UINT n) {
    uint64_t h = 1469598103934665603ull; const uint32_t *d = (const uint32_t *)p;
    for (UINT i = 0; i < n / 4; i++) { h ^= d[i]; h *= 1099511628211ull; }
    return h;
}
uint64_t xtex_mem_hash(XPixC *p) {
    TexInfo ti; if (!xtex_info(p->Format, p->Size, &ti)) return 0;
    return hash_all((const uint8_t *)XBOX_PTR(mm_phys_to_virt(p->Data)), xtex_level_offset(ti, 1, 0));
}
static void upload(IDirect3DBaseTexture9 *bt, const FmtDesc *fd, const TexInfo &ti, const uint8_t *src);
void rt_sync_writes(RTEntry *e, XPixC *p) {
    e->locked = 0;
    TexInfo ti;
    if (!e->surf || e->is_depth || !xtex_info(p->Format, p->Size, &ti) || ti.compressed || ti.cube || ti.d > 1 || ti.w != e->w || ti.h != e->h) return;
    if (xtex_mem_hash(p) == e->locked_hash) return;
    ti.levels = 1;
    IDirect3DTexture9 *sys = nullptr; IDirect3DSurface9 *ss = nullptr, *vid = nullptr;
    if (SUCCEEDED(g_dev->CreateTexture(ti.w, ti.h, 1, 0, ti.d3dfmt, D3DPOOL_SYSTEMMEM, &sys, NULL)) && SUCCEEDED(sys->GetSurfaceLevel(0, &ss)) &&
        SUCCEEDED(g_dev->CreateRenderTarget(ti.w, ti.h, ti.d3dfmt, D3DMULTISAMPLE_NONE, 0, FALSE, &vid, NULL))) {
        upload(sys, fmt_desc(ti.fmt), ti, (const uint8_t *)XBOX_PTR(mm_phys_to_virt(p->Data)));
        HRESULT hr = g_dev->UpdateSurface(ss, NULL, vid, NULL);
        if (SUCCEEDED(hr)) hr = g_dev->StretchRect(vid, NULL, e->surf, NULL, D3DTEXF_LINEAR);
        static int n; if (n++ < 10 || FAILED(hr)) LOG("title wrote into render target %08lX %ux%u: updated (%08lX)", p->Data, ti.w, ti.h, hr);
    } else LOG("render target %08lX: cannot take over the title's writes", p->Data);
    if (vid) vid->Release(); if (ss) ss->Release(); if (sys) sys->Release();
}

void xtex_frame(void) { g_frame++; }
void xtex_mark_dirty(DWORD data) {
    for (auto &kv : g_tex) if ((uint32_t)(kv.first >> 32) == data) kv.second.dirty = 1;
}

static void upload(IDirect3DBaseTexture9 *bt, const FmtDesc *fd, const TexInfo &ti, const uint8_t *src) {
    UINT faces = ti.cube ? 6 : 1;
    for (UINT f = 0; f < faces; f++) for (UINT l = 0; l < ti.levels; l++) {
        UINT w = ti.w >> l, h = ti.h >> l; if (!w) w = 1; if (!h) h = 1;
        const uint8_t *s = src + xtex_level_offset(ti, l, f);
        D3DLOCKED_RECT lr; HRESULT hr;
        if (ti.cube) hr = ((IDirect3DCubeTexture9 *)bt)->LockRect((D3DCUBEMAP_FACES)f, l, &lr, NULL, 0);
        else if (ti.d > 1) {
            D3DLOCKED_BOX lb; IDirect3DVolumeTexture9 *vt = (IDirect3DVolumeTexture9 *)bt;
            if (FAILED(vt->LockBox(l, &lb, NULL, 0))) continue;
            UINT d = ti.d >> l; if (!d) d = 1;
            /* volume: decode slice by slice (treat as linear-ordered slices of swizzled 2D) */
            UINT slice = w * h * fd->bpp / 8;
            for (UINT z = 0; z < d; z++) decode_level(fd, ti, s + z * slice, w, h, (uint8_t *)lb.pBits + z * lb.SlicePitch, lb.RowPitch);
            vt->UnlockBox(l);
            continue;
        } else hr = ((IDirect3DTexture9 *)bt)->LockRect(l, &lr, NULL, 0);
        if (FAILED(hr)) { LOG("tex: LockRect failed %08lX", hr); continue; }
        if (ti.compressed && ti.d3dfmt == D3DFMT_A8R8G8B8) decode_dxt(fd->kind, s, w, h, (uint8_t *)lr.pBits, lr.Pitch);
        else if (ti.compressed) {
            UINT bw = (w + 3) / 4, bh = (h + 3) / 4, bs = ti.bpp == 4 ? 8 : 16;
            for (UINT y = 0; y < bh; y++) memcpy((uint8_t *)lr.pBits + y * lr.Pitch, s + y * bw * bs, bw * bs);
        } else decode_level(fd, ti, s, w, h, (uint8_t *)lr.pBits, lr.Pitch);
        if (ti.cube) ((IDirect3DCubeTexture9 *)bt)->UnlockRect((D3DCUBEMAP_FACES)f, l);
        else ((IDirect3DTexture9 *)bt)->UnlockRect(l);
    }
}

IDirect3DBaseTexture9 *xtex_get(XPixC *t) {
    if (!t) return nullptr;
    RTEntry *rt = rt_find(t->Data);
    if (rt && rt->tex) { if (rt->locked) rt_sync_writes(rt, t); return rt->tex; }
    TexInfo ti;
    if (!xtex_info(t->Format, t->Size, &ti)) {
        static int warned; if (warned++ < 20) LOG("tex: unknown format %02X (Format=%08lX)", XFMT_FORMAT(t->Format), t->Format);
        return nullptr;
    }
    const FmtDesc *fd = fmt_desc(ti.fmt);
    if (ti.compressed && ((ti.w & 3) || (ti.h & 3))) ti.d3dfmt = D3DFMT_A8R8G8B8;   /* D3D9 needs DXT level 0 in whole blocks */
    uint64_t key = ((uint64_t)t->Data << 32) | (t->Format ^ (t->Size * 2654435761u));
    const uint8_t *src = (const uint8_t *)XBOX_PTR(mm_phys_to_virt(t->Data));
    UINT bytes = xtex_level_offset(ti, ti.levels, 0); if (ti.cube) bytes = xtex_level_offset(ti, 0, 6);
    auto it = g_tex.find(key);
    if (it != g_tex.end()) {
        TexEntry &e = it->second;
        if (!e.tex) return nullptr;
        if (e.frame_checked != g_frame) {
            e.frame_checked = g_frame;
            uint64_t h = 0;
            __try { h = hash_mem(src, bytes); } __except (1) { return e.tex; }
            if (h != e.hash || e.dirty) { e.hash = h; e.dirty = 0; __try { upload(e.tex, fd, ti, src); } __except (1) {}
                }
        }
        return e.tex;
    }
    IDirect3DBaseTexture9 *bt = nullptr; HRESULT hr;
    if (ti.cube) hr = g_dev->CreateCubeTexture(ti.w, ti.levels, 0, ti.d3dfmt, D3DPOOL_MANAGED, (IDirect3DCubeTexture9 **)&bt, NULL);
    else if (ti.d > 1) hr = g_dev->CreateVolumeTexture(ti.w, ti.h, ti.d, ti.levels, 0, ti.d3dfmt, D3DPOOL_MANAGED, (IDirect3DVolumeTexture9 **)&bt, NULL);
    else hr = g_dev->CreateTexture(ti.w, ti.h, ti.levels, 0, ti.d3dfmt, D3DPOOL_MANAGED, (IDirect3DTexture9 **)&bt, NULL);
    if (FAILED(hr)) { LOG("tex: create %ux%u %s failed %08lX", ti.w, ti.h, fd->name, hr); TexEntry z = { nullptr, 0, g_frame, bytes, 0 }; g_tex[key] = z; return nullptr; }
    TexEntry e = { bt, 0, g_frame, bytes, 0 };
    __try { e.hash = hash_mem(src, bytes); upload(bt, fd, ti, src); }
    __except (1) { LOG("tex: fault reading texture data %08lX", t->Data); }
    g_tex[key] = e;
    if (!ti.cube && ti.d <= 1) { D3DLOCKED_RECT lr; IDirect3DTexture9 *tt = (IDirect3DTexture9 *)bt; D3DSURFACE_DESC sd; tt->GetLevelDesc(0, &sd);
        if (SUCCEEDED(tt->LockRect(0, &lr, NULL, D3DLOCK_READONLY))) { DWORD *q = (DWORD *)lr.pBits; static int nl2; if (nl2++ < 3) LOG("tex: readback fmt=%d pool=%d %ux%u pitch=%d: %08lX %08lX %08lX %08lX | src %08lX %08lX %08lX %08lX", sd.Format, sd.Pool, sd.Width, sd.Height, lr.Pitch, q[0], q[1], q[2], q[3], ((DWORD*)src)[0], ((DWORD*)src)[1], ((DWORD*)src)[2], ((DWORD*)src)[3]); tt->UnlockRect(0); } }
    static int nlog; if (0 && nlog++ < 30) LOG("tex: created %ux%u %s lv=%u data=%08lX -> %p", ti.w, ti.h, fd->name, ti.levels, t->Data, bt);
    return bt;
}
