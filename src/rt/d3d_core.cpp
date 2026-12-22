#include <intrin.h>
/* Xbox D3D8 API (XDK 5659) implemented on Direct3D 9.
 * All Xbox render/texture state lives in the title's own D3D globals (inline XDK code writes them
 * directly); this layer reads those arrays at draw time and mirrors them onto the D3D9 device. */
#include "d3d_internal.h"
#include <math.h>
#include <algorithm>

extern "C" HWND g_hwnd;
extern "C" void thread_dump_all(void);
extern "C" void thread_sample_current(void);
extern "C" int g_win_w, g_win_h;

IDirect3DDevice9 *g_dev;
float g_rscale = 1.0f, g_rscale_x = 1.0f;
int g_widescreen;
/* In widescreen the title shows screens authored for 4:3 (hint cards, pause book, menus) through a centred 4:3
 * camera viewport (80,0 480x480 of the anamorphic 640x480 frame) with black bars. Each camera has its own aspect
 * type (table at 0x42A460), and the art does not extend past 4:3. Option "fill the screen": a frame that drew to the
 * back buffer through such a viewport is presented cropped to that region and stretched to 16:9. */
extern "C" int g_verbose;
static int g_pillar_active; static float g_pb_x0, g_pb_k = 1.0f;
static int g_sc_on; static RECT g_sc_raw; static void apply_scissor();
static float g_blit_u0 = 0.0f, g_blit_u1 = 1.0f;
static void set_rscale(float s) { g_rscale = s; g_rscale_x = g_widescreen ? s * 4.0f / 3.0f : s; }
static IDirect3D9 *g_d3d;
static CRITICAL_SECTION g_d3d_cs;

/* ---------------- device-level state ---------------- */
struct Stream { XRes *vb; UINT stride; };
static Stream g_streams[16];
static DWORD g_vshader;                 /* FVF or (XVShader* | 1) */
static XVShader *g_vsinput_override;
static DWORD g_pshader;                 /* XPixelShader* or 0 */
static XPixC *g_textures[4];
static float g_vsc[192][4]; static int g_vsc_dirty = 1;
static float g_vdef[16][4];
static float g_vp_scale[4], g_vp_off[4]; static DWORD g_const_mode;
static D3DMATRIX g_xforms[10];
static struct { DWORD X, Y, Width, Height; float MinZ, MaxZ; } g_vp = { 0, 0, 640, 480, 0, 1 };
static XSurf *g_cur_rt, *g_cur_z;
static XSurf g_backbuf, g_frontbuf, g_autodepth;
static UINT g_bb_w = 640, g_bb_h = 480;
static DWORD g_fence;
static void (__cdecl *g_vblank_cb)(void *);
static volatile DWORD g_vblank_count, g_swap_count, g_swap_done_pending;
static DWORD g_presentation_interval = 1;
static int g_in_scene;

static DWORD g_applied_rs[XRS_MAX]; static int g_rs_valid;
static UINT g_draws_frame; static int g_log_draws;
static DWORD g_applied_tss[4][XTSS_MAX]; static int g_tss_valid;

/* render targets */
static std::vector<RTEntry> g_rts;
RTEntry *rt_find(DWORD data) {
    for (auto &r : g_rts) if (r.data == data) return &r;
    return nullptr;
}
static IDirect3DSurface9 *g_main_rt, *g_main_z;
static IDirect3DTexture9 *g_main_rt_tex;
static IDirect3DTexture9 *g_post_tex[2]; static IDirect3DSurface9 *g_post_surf[2];
static UINT g_bbuf_w, g_bbuf_h;
extern "C" { volatile LONG g_shot_request; }

/* dynamic geometry buffers */
static IDirect3DVertexBuffer9 *g_dvb; static UINT g_dvb_pos; static const UINT DVB_SIZE = 32 << 20;
static IDirect3DIndexBuffer9 *g_dib; static UINT g_dib_pos; static const UINT DIB_SIZE = 4 << 20;

/* ---------------- helpers ---------------- */
static float dw2f(DWORD d) { float f; memcpy(&f, &d, 4); return f; }

struct XPixelShader { DWORD def[60]; };

static void surf_dims(XPixC *s, UINT *w, UINT *h) {
    if (s->Size) { *w = (s->Size & 0xFFF) + 1; *h = ((s->Size >> 12) & 0xFFF) + 1; }
    else { *w = 1u << XFMT_USIZE(s->Format); *h = 1u << XFMT_VSIZE(s->Format); }
}

static RTEntry *rt_get(XSurf *s, int depth) {
    if (!s) return nullptr;
    RTEntry *e = rt_find(s->Data);
    UINT w, h; surf_dims((XPixC *)s, &w, &h);
    if (e && e->w == w && e->h == h && e->is_depth == depth) return e;
    if (e) { if (e->tex) e->tex->Release(); if (e->surf) e->surf->Release(); e->tex = nullptr; e->surf = nullptr; }
    RTEntry n = { s->Data, w, h, nullptr, nullptr, depth, (int)XFMT_FORMAT(s->Format), 0, 0 };
    UINT sw = (UINT)(w * g_rscale_x), sh = (UINT)(h * g_rscale);
    HRESULT hr;
    if (depth) hr = g_dev->CreateDepthStencilSurface(sw, sh, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &n.surf, NULL);
    else {
        hr = g_dev->CreateTexture(sw, sh, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &n.tex, NULL);
        if (SUCCEEDED(hr)) n.tex->GetSurfaceLevel(0, &n.surf);
    }
    if (FAILED(hr)) { LOG("RT create %ux%u depth=%d failed %08lX", w, h, depth, hr); return nullptr; }
    LOG("RT created: data=%08lX %ux%u %s fmt=%s", s->Data, w, h, depth ? "depth" : "color", xfmt_name(n.fmt));
    if (e) { *e = n; return e; }
    g_rts.push_back(n);
    return &g_rts.back();
}

static IDirect3DSurface9 *color_surface(XSurf *s) {
    if (!s || s == &g_backbuf || s->Data == g_backbuf.Data) return g_main_rt;
    RTEntry *e = rt_get(s, 0);
    if (e && e->locked) rt_sync_writes(e, (XPixC *)s);
    return e ? e->surf : g_main_rt;
}
static IDirect3DSurface9 *depth_surface(XSurf *s) {
    if (!s) return nullptr;
    if (s == &g_autodepth || s->Data == g_autodepth.Data) return g_main_z;
    RTEntry *e = rt_get(s, 1); return e ? e->surf : nullptr;
}

static void begin_scene() { if (!g_in_scene) { g_dev->BeginScene(); g_in_scene = 1; } }

/* ---------------- render state mapping ---------------- */
static DWORD map_cmp(DWORD v) { return (v >= 0x200 && v <= 0x207) ? v - 0x200 + 1 : D3DCMP_ALWAYS; }
static DWORD map_blend(DWORD v) {
    switch (v) { case 0: return D3DBLEND_ZERO; case 1: return D3DBLEND_ONE; case 0x300: return D3DBLEND_SRCCOLOR; case 0x301: return D3DBLEND_INVSRCCOLOR;
    case 0x302: return D3DBLEND_SRCALPHA; case 0x303: return D3DBLEND_INVSRCALPHA; case 0x304: return D3DBLEND_DESTALPHA; case 0x305: return D3DBLEND_INVDESTALPHA;
    case 0x306: return D3DBLEND_DESTCOLOR; case 0x307: return D3DBLEND_INVDESTCOLOR; case 0x308: return D3DBLEND_SRCALPHASAT;
    case 0x8001: case 0x8003: return D3DBLEND_BLENDFACTOR; case 0x8002: case 0x8004: return D3DBLEND_INVBLENDFACTOR; }
    return D3DBLEND_ONE;
}
static DWORD map_blendop(DWORD v) {
    switch (v) { case 0x8006: return D3DBLENDOP_ADD; case 0x800A: return D3DBLENDOP_SUBTRACT; case 0x800B: return D3DBLENDOP_REVSUBTRACT;
    case 0x8007: return D3DBLENDOP_MIN; case 0x8008: return D3DBLENDOP_MAX; case 0xF006: return D3DBLENDOP_ADD; case 0xF005: return D3DBLENDOP_REVSUBTRACT; }
    return D3DBLENDOP_ADD;
}
static DWORD map_stencilop(DWORD v) {
    switch (v) { case 0x1E00: return D3DSTENCILOP_KEEP; case 0: return D3DSTENCILOP_ZERO; case 0x1E01: return D3DSTENCILOP_REPLACE; case 0x1E02: return D3DSTENCILOP_INCRSAT;
    case 0x1E03: return D3DSTENCILOP_DECRSAT; case 0x150A: return D3DSTENCILOP_INVERT; case 0x8507: return D3DSTENCILOP_INCR; case 0x8508: return D3DSTENCILOP_DECR; }
    return D3DSTENCILOP_KEEP;
}
static DWORD map_wrap(DWORD v) { return ((v & 0x10) ? 1 : 0) | ((v & 0x1000) ? 2 : 0) | ((v & 0x100000) ? 4 : 0); }

static void apply_render_states() {
    const DWORD *rs = XD3D_RENDERSTATE;
    for (int i = XRS_ZFUNC; i < XRS_MAX; i++) {
        DWORD v = rs[i];
        if (g_rs_valid && g_applied_rs[i] == v) continue;
        g_applied_rs[i] = v;
        switch (i) {
        case XRS_ZFUNC: g_dev->SetRenderState(D3DRS_ZFUNC, map_cmp(v)); break;
        case XRS_ALPHAFUNC: g_dev->SetRenderState(D3DRS_ALPHAFUNC, map_cmp(v)); break;
        case XRS_ALPHABLENDENABLE: g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, v != 0); break;
        case XRS_ALPHATESTENABLE: g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, v != 0); break;
        case XRS_ALPHAREF: g_dev->SetRenderState(D3DRS_ALPHAREF, v & 0xFF); break;
        case XRS_SRCBLEND: g_dev->SetRenderState(D3DRS_SRCBLEND, map_blend(v)); break;
        case XRS_DESTBLEND: g_dev->SetRenderState(D3DRS_DESTBLEND, map_blend(v)); break;
        case XRS_ZWRITEENABLE: g_dev->SetRenderState(D3DRS_ZWRITEENABLE, v != 0); break;
        case XRS_DITHERENABLE: g_dev->SetRenderState(D3DRS_DITHERENABLE, v != 0); break;
        case XRS_SHADEMODE: g_dev->SetRenderState(D3DRS_SHADEMODE, v == 0x1D00 ? D3DSHADE_FLAT : D3DSHADE_GOURAUD); break;
        case XRS_COLORWRITEENABLE: g_dev->SetRenderState(D3DRS_COLORWRITEENABLE, ((v & 0x10000) ? 1 : 0) | ((v & 0x100) ? 2 : 0) | ((v & 1) ? 4 : 0) | ((v & 0x1000000) ? 8 : 0)); break;
        case XRS_STENCILZFAIL: g_dev->SetRenderState(D3DRS_STENCILZFAIL, map_stencilop(v)); break;
        case XRS_STENCILPASS: g_dev->SetRenderState(D3DRS_STENCILPASS, map_stencilop(v)); break;
        case XRS_STENCILFUNC: g_dev->SetRenderState(D3DRS_STENCILFUNC, map_cmp(v)); break;
        case XRS_STENCILREF: g_dev->SetRenderState(D3DRS_STENCILREF, v); break;
        case XRS_STENCILMASK: g_dev->SetRenderState(D3DRS_STENCILMASK, v); break;
        case XRS_STENCILWRITEMASK: g_dev->SetRenderState(D3DRS_STENCILWRITEMASK, v); break;
        case XRS_BLENDOP: g_dev->SetRenderState(D3DRS_BLENDOP, map_blendop(v)); break;
        case XRS_BLENDCOLOR: g_dev->SetRenderState(D3DRS_BLENDFACTOR, v); break;
        case XRS_POLYGONOFFSETZSLOPESCALE: case XRS_POLYGONOFFSETZOFFSET: case XRS_SOLIDOFFSETENABLE: {
            int on = rs[XRS_SOLIDOFFSETENABLE] != 0;
            float slope = on ? dw2f(rs[XRS_POLYGONOFFSETZSLOPESCALE]) : 0, bias = on ? dw2f(rs[XRS_POLYGONOFFSETZOFFSET]) / 16777215.0f : 0;
            g_dev->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, *(DWORD *)&slope); g_dev->SetRenderState(D3DRS_DEPTHBIAS, *(DWORD *)&bias); break; }
        case XRS_FOGENABLE: g_dev->SetRenderState(D3DRS_FOGENABLE, v != 0); break;
        case XRS_FOGTABLEMODE: g_dev->SetRenderState(D3DRS_FOGTABLEMODE, v); break;
        case XRS_FOGSTART: g_dev->SetRenderState(D3DRS_FOGSTART, v); break;
        case XRS_FOGEND: g_dev->SetRenderState(D3DRS_FOGEND, v); break;
        case XRS_FOGDENSITY: g_dev->SetRenderState(D3DRS_FOGDENSITY, v); break;
        case XRS_RANGEFOGENABLE: g_dev->SetRenderState(D3DRS_RANGEFOGENABLE, v != 0); break;
        case XRS_WRAP0: case XRS_WRAP1: case XRS_WRAP2: case XRS_WRAP3: g_dev->SetRenderState((D3DRENDERSTATETYPE)(D3DRS_WRAP0 + i - XRS_WRAP0), map_wrap(v)); break;
        case XRS_LIGHTING: g_dev->SetRenderState(D3DRS_LIGHTING, v != 0); break;
        case XRS_SPECULARENABLE: g_dev->SetRenderState(D3DRS_SPECULARENABLE, v != 0); break;
        case XRS_LOCALVIEWER: g_dev->SetRenderState(D3DRS_LOCALVIEWER, v != 0); break;
        case XRS_COLORVERTEX: g_dev->SetRenderState(D3DRS_COLORVERTEX, v != 0); break;
        case XRS_SPECULARMATERIALSOURCE: g_dev->SetRenderState(D3DRS_SPECULARMATERIALSOURCE, v); break;
        case XRS_DIFFUSEMATERIALSOURCE: g_dev->SetRenderState(D3DRS_DIFFUSEMATERIALSOURCE, v); break;
        case XRS_AMBIENTMATERIALSOURCE: g_dev->SetRenderState(D3DRS_AMBIENTMATERIALSOURCE, v); break;
        case XRS_EMISSIVEMATERIALSOURCE: g_dev->SetRenderState(D3DRS_EMISSIVEMATERIALSOURCE, v); break;
        case XRS_AMBIENT: g_dev->SetRenderState(D3DRS_AMBIENT, v); break;
        case XRS_POINTSIZE: g_dev->SetRenderState(D3DRS_POINTSIZE, v); break;
        case XRS_POINTSIZE_MIN: g_dev->SetRenderState(D3DRS_POINTSIZE_MIN, v); break;
        case XRS_POINTSPRITEENABLE: g_dev->SetRenderState(D3DRS_POINTSPRITEENABLE, v != 0); break;
        case XRS_POINTSCALEENABLE: g_dev->SetRenderState(D3DRS_POINTSCALEENABLE, v != 0); break;
        case XRS_POINTSCALE_A: g_dev->SetRenderState(D3DRS_POINTSCALE_A, v); break;
        case XRS_POINTSCALE_B: g_dev->SetRenderState(D3DRS_POINTSCALE_B, v); break;
        case XRS_POINTSCALE_C: g_dev->SetRenderState(D3DRS_POINTSCALE_C, v); break;
        case XRS_POINTSIZE_MAX: g_dev->SetRenderState(D3DRS_POINTSIZE_MAX, v); break;
        case XRS_VERTEXBLEND: g_dev->SetRenderState(D3DRS_VERTEXBLEND, v == 0 ? 0 : v == 1 ? 1 : v == 3 ? 2 : v == 5 ? 3 : 0); break;
        case XRS_FOGCOLOR: g_dev->SetRenderState(D3DRS_FOGCOLOR, v); break;
        case XRS_FILLMODE: g_dev->SetRenderState(D3DRS_FILLMODE, v == 0x1B00 ? D3DFILL_POINT : v == 0x1B01 ? D3DFILL_WIREFRAME : D3DFILL_SOLID); break;
        case XRS_NORMALIZENORMALS: g_dev->SetRenderState(D3DRS_NORMALIZENORMALS, v != 0); break;
        case XRS_ZENABLE: g_dev->SetRenderState(D3DRS_ZENABLE, v); break;
        case XRS_STENCILENABLE: g_dev->SetRenderState(D3DRS_STENCILENABLE, v != 0); break;
        case XRS_STENCILFAIL: g_dev->SetRenderState(D3DRS_STENCILFAIL, map_stencilop(v)); break;
        case XRS_CULLMODE: g_dev->SetRenderState(D3DRS_CULLMODE, v == 0 ? D3DCULL_NONE : v == 0x900 ? D3DCULL_CW : D3DCULL_CCW); break;
        case XRS_TEXTUREFACTOR: g_dev->SetRenderState(D3DRS_TEXTUREFACTOR, v); break;
        case XRS_EDGEANTIALIAS: g_dev->SetRenderState(D3DRS_ANTIALIASEDLINEENABLE, v != 0); break;
        default: break;
        }
    }
    g_rs_valid = 1;
}

static DWORD map_top(DWORD v) {
    static const DWORD m[] = { 0, D3DTOP_DISABLE, D3DTOP_SELECTARG1, D3DTOP_SELECTARG2, D3DTOP_MODULATE, D3DTOP_MODULATE2X, D3DTOP_MODULATE4X,
        D3DTOP_ADD, D3DTOP_ADDSIGNED, D3DTOP_ADDSIGNED2X, D3DTOP_SUBTRACT, D3DTOP_ADDSMOOTH, D3DTOP_BLENDDIFFUSEALPHA, D3DTOP_BLENDCURRENTALPHA,
        D3DTOP_BLENDTEXTUREALPHA, D3DTOP_BLENDFACTORALPHA, D3DTOP_BLENDTEXTUREALPHAPM, D3DTOP_PREMODULATE, D3DTOP_MODULATEALPHA_ADDCOLOR,
        D3DTOP_MODULATECOLOR_ADDALPHA, D3DTOP_MODULATEINVALPHA_ADDCOLOR, D3DTOP_MODULATEINVCOLOR_ADDALPHA, D3DTOP_DOTPRODUCT3,
        D3DTOP_MULTIPLYADD, D3DTOP_LERP, D3DTOP_BUMPENVMAP, D3DTOP_BUMPENVMAPLUMINANCE };
    return v < sizeof(m) / sizeof(m[0]) ? m[v] : D3DTOP_DISABLE;
}
static DWORD map_addr(DWORD v) { return v == 5 ? D3DTADDRESS_CLAMP : (v >= 1 && v <= 4) ? v : D3DTADDRESS_WRAP; }
static DWORD map_filt(DWORD v) { return v > 3 ? D3DTEXF_LINEAR : v; }
static DWORD map_filt_mm(DWORD v) { return v == 0 ? D3DTEXF_POINT : map_filt(v); }

static void apply_sampler_states(int ffp_tss) {
    static LONG last_aniso = -1;
    if (last_aniso != g_cfg.aniso) { last_aniso = g_cfg.aniso; g_tss_valid = 0; }
    for (int s = 0; s < 4; s++) {
        const DWORD *t = XD3D_TEXTURESTATE + s * 32;
        for (int i = 0; i < XTSS_MAX; i++) {
            DWORD v = t[i];
            if (g_tss_valid && g_applied_tss[s][i] == v) continue;
            g_applied_tss[s][i] = v;
            switch (i) {
            case XTSS_ADDRESSU: g_dev->SetSamplerState(s, D3DSAMP_ADDRESSU, map_addr(v)); break;
            case XTSS_ADDRESSV: g_dev->SetSamplerState(s, D3DSAMP_ADDRESSV, map_addr(v)); break;
            case XTSS_ADDRESSW: g_dev->SetSamplerState(s, D3DSAMP_ADDRESSW, map_addr(v)); break;
            case XTSS_MAGFILTER: g_dev->SetSamplerState(s, D3DSAMP_MAGFILTER, map_filt_mm(v)); break;
            case XTSS_MINFILTER: {
                DWORD f = map_filt_mm(v);
                if (g_cfg.aniso > 1 && f >= D3DTEXF_LINEAR) { f = D3DTEXF_ANISOTROPIC; g_dev->SetSamplerState(s, D3DSAMP_MAXANISOTROPY, g_cfg.aniso); }
                g_dev->SetSamplerState(s, D3DSAMP_MINFILTER, f); break; }
            case XTSS_MIPFILTER: g_dev->SetSamplerState(s, D3DSAMP_MIPFILTER, map_filt(v)); break;
            case XTSS_MIPMAPLODBIAS: g_dev->SetSamplerState(s, D3DSAMP_MIPMAPLODBIAS, v); break;
            case XTSS_MAXMIPLEVEL: g_dev->SetSamplerState(s, D3DSAMP_MAXMIPLEVEL, v); break;
            case XTSS_MAXANISOTROPY: if (g_cfg.aniso <= 1) g_dev->SetSamplerState(s, D3DSAMP_MAXANISOTROPY, v ? v : 1); break;
            case XTSS_BORDERCOLOR: g_dev->SetSamplerState(s, D3DSAMP_BORDERCOLOR, v); break;
            case XTSS_COLOROP: g_dev->SetTextureStageState(s, D3DTSS_COLOROP, map_top(v)); break;
            case XTSS_COLORARG0: g_dev->SetTextureStageState(s, D3DTSS_COLORARG0, v); break;
            case XTSS_COLORARG1: g_dev->SetTextureStageState(s, D3DTSS_COLORARG1, v); break;
            case XTSS_COLORARG2: g_dev->SetTextureStageState(s, D3DTSS_COLORARG2, v); break;
            case XTSS_ALPHAOP: g_dev->SetTextureStageState(s, D3DTSS_ALPHAOP, map_top(v)); break;
            case XTSS_ALPHAARG0: g_dev->SetTextureStageState(s, D3DTSS_ALPHAARG0, v); break;
            case XTSS_ALPHAARG1: g_dev->SetTextureStageState(s, D3DTSS_ALPHAARG1, v); break;
            case XTSS_ALPHAARG2: g_dev->SetTextureStageState(s, D3DTSS_ALPHAARG2, v); break;
            case XTSS_RESULTARG: g_dev->SetTextureStageState(s, D3DTSS_RESULTARG, v); break;
            case XTSS_TEXTURETRANSFORMFLAGS: g_dev->SetTextureStageState(s, D3DTSS_TEXTURETRANSFORMFLAGS, v); break;
            case XTSS_BUMPENVMAT00: g_dev->SetTextureStageState(s, D3DTSS_BUMPENVMAT00, v); break;
            case XTSS_BUMPENVMAT01: g_dev->SetTextureStageState(s, D3DTSS_BUMPENVMAT01, v); break;
            case XTSS_BUMPENVMAT10: g_dev->SetTextureStageState(s, D3DTSS_BUMPENVMAT10, v); break;
            case XTSS_BUMPENVMAT11: g_dev->SetTextureStageState(s, D3DTSS_BUMPENVMAT11, v); break;
            case XTSS_BUMPENVLSCALE: g_dev->SetTextureStageState(s, D3DTSS_BUMPENVLSCALE, v); break;
            case XTSS_BUMPENVLOFFSET: g_dev->SetTextureStageState(s, D3DTSS_BUMPENVLOFFSET, v); break;
            case XTSS_TEXCOORDINDEX: g_dev->SetTextureStageState(s, D3DTSS_TEXCOORDINDEX, v); break;
            default: break;
            }
        }
    }
    g_tss_valid = 1;
    (void)ffp_tss;
}

/* ---------------- shaders / vertex layout ---------------- */
static XVShader *cur_vs() { return (g_vshader & 1) ? (XVShader *)(uintptr_t)(g_vshader & ~1u) : nullptr; }

/* Xbox vertex data types */
static int vtype_size(int t) {
    switch (t) {
    case 0x12: return 4; case 0x22: return 8; case 0x32: return 12; case 0x42: return 16; case 0x40: return 4;
    case 0x25: return 4; case 0x45: return 8; case 0x11: return 2; case 0x21: return 4; case 0x31: return 6; case 0x41: return 8;
    case 0x16: return 4; case 0x15: return 2; case 0x35: return 6; case 0x14: return 1; case 0x24: return 2; case 0x34: return 3; case 0x44: return 4;
    case 0x72: return 12; case 0x02: return 0;
    }
    return 0;
}
/* convert one attribute to float4 */
static void vtype_read(int t, const uint8_t *p, float *o) {
    o[0] = o[1] = o[2] = 0; o[3] = 1;
    switch (t) {
    case 0x12: o[0] = ((float *)p)[0]; break;
    case 0x22: o[0] = ((float *)p)[0]; o[1] = ((float *)p)[1]; break;
    case 0x32: o[0] = ((float *)p)[0]; o[1] = ((float *)p)[1]; o[2] = ((float *)p)[2]; break;
    case 0x42: memcpy(o, p, 16); break;
    case 0x40: { DWORD c = *(DWORD *)p; o[0] = ((c >> 16) & 255) / 255.f; o[1] = ((c >> 8) & 255) / 255.f; o[2] = (c & 255) / 255.f; o[3] = (c >> 24) / 255.f; break; }
    case 0x15: o[0] = ((short *)p)[0]; break;
    case 0x25: o[0] = ((short *)p)[0]; o[1] = ((short *)p)[1]; break;
    case 0x35: o[0] = ((short *)p)[0]; o[1] = ((short *)p)[1]; o[2] = ((short *)p)[2]; break;
    case 0x45: for (int i = 0; i < 4; i++) o[i] = ((short *)p)[i]; break;
    case 0x11: o[0] = ((short *)p)[0] / 32767.f; break;
    case 0x21: for (int i = 0; i < 2; i++) o[i] = ((short *)p)[i] / 32767.f; break;
    case 0x31: for (int i = 0; i < 3; i++) o[i] = ((short *)p)[i] / 32767.f; break;
    case 0x41: for (int i = 0; i < 4; i++) o[i] = ((short *)p)[i] / 32767.f; break;
    case 0x14: o[0] = p[0] / 255.f; break;
    case 0x24: o[0] = p[0] / 255.f; o[1] = p[1] / 255.f; break;
    case 0x34: for (int i = 0; i < 3; i++) o[i] = p[i] / 255.f; break;
    case 0x44: for (int i = 0; i < 4; i++) o[i] = p[i] / 255.f; break;
    case 0x16: { DWORD v = *(DWORD *)p; int x = (int)(v << 21) >> 21, y = (int)(v << 10) >> 21, z = (int)v >> 22;
        o[0] = x / 1023.f; o[1] = y / 1023.f; o[2] = z / 511.f; break; }
    case 0x72: o[0] = ((float *)p)[0]; o[1] = ((float *)p)[1]; o[3] = ((float *)p)[2]; break;
    }
}

/* FFP register meaning for Xbox fixed-function declarations */
static void ffp_usage(int reg, BYTE *usage, BYTE *idx) {
    static const BYTE u[] = { D3DDECLUSAGE_POSITION, D3DDECLUSAGE_BLENDWEIGHT, D3DDECLUSAGE_NORMAL, D3DDECLUSAGE_COLOR, D3DDECLUSAGE_COLOR,
        D3DDECLUSAGE_FOG, D3DDECLUSAGE_PSIZE, D3DDECLUSAGE_COLOR, D3DDECLUSAGE_COLOR, D3DDECLUSAGE_TEXCOORD, D3DDECLUSAGE_TEXCOORD,
        D3DDECLUSAGE_TEXCOORD, D3DDECLUSAGE_TEXCOORD, D3DDECLUSAGE_TEXCOORD, D3DDECLUSAGE_TEXCOORD, D3DDECLUSAGE_TEXCOORD };
    static const BYTE x[] = { 0, 0, 0, 0, 1, 0, 0, 2, 3, 0, 1, 2, 3, 4, 5, 6 };
    *usage = u[reg & 15]; *idx = x[reg & 15];
}

/* Prepared geometry: all attributes converted to float4 per register into one interleaved stream. */
static UINT g_conv_regs;   /* register mask in the converted stream */

/* Upload vertices [first, first+count) of all active streams into the dynamic VB as float4 per register.
 * Returns the byte offset in the VB and sets *stride. */
static bool upload_vertices(XVShader *vs, UINT first, UINT count, UINT *vb_off, UINT *out_stride, const uint8_t *up_data, UINT up_stride) {
    /* gather element list */
    struct E { int reg; int xtype; const uint8_t *base; UINT stride; int offset; };
    E els[16]; int ne = 0;
    if (vs) {
        for (auto &e : vs->elems) {
            const uint8_t *base; UINT stride;
            if (up_data) { if (e.stream != 0) continue; base = up_data; stride = up_stride; }
            else { Stream &st = g_streams[e.stream]; if (!st.vb) continue; base = (const uint8_t *)XBOX_PTR(mm_phys_to_virt(st.vb->Data)); stride = st.stride; }
            if (ne < 16) els[ne++] = { e.reg, e.xtype, base, stride, e.offset };
        }
    } else {
        /* FVF */
        DWORD fvf = g_vshader; int off = 0;
        const uint8_t *base; UINT stride;
        if (up_data) { base = up_data; stride = up_stride; } else { if (!g_streams[0].vb) return false; base = (const uint8_t *)XBOX_PTR(mm_phys_to_virt(g_streams[0].vb->Data)); stride = g_streams[0].stride; }
        DWORD pos = fvf & 0xE;
        if (pos == 2) { els[ne++] = { 0, 0x32, base, stride, off }; off += 12; }
        else if (pos == 4) { els[ne++] = { 0, 0x42, base, stride, off }; off += 16; }
        else if (pos >= 6) { els[ne++] = { 0, 0x32, base, stride, off }; off += 12; int nb = (pos - 4) / 2; if (nb > 0) { els[ne++] = { 1, nb == 1 ? 0x12 : nb == 2 ? 0x22 : nb == 3 ? 0x32 : 0x42, base, stride, off }; off += nb * 4; } }
        if (fvf & 0x10) { els[ne++] = { 2, 0x32, base, stride, off }; off += 12; }
        if (fvf & 0x20) { els[ne++] = { 6, 0x12, base, stride, off }; off += 4; }
        if (fvf & 0x40) { els[ne++] = { 3, 0x40, base, stride, off }; off += 4; }
        if (fvf & 0x80) { els[ne++] = { 4, 0x40, base, stride, off }; off += 4; }
        int ntex = (fvf >> 8) & 0xF;
        for (int t = 0; t < ntex && ne < 16; t++) {
            int fmt = (fvf >> (16 + t * 2)) & 3; int n = fmt == 0 ? 2 : fmt == 1 ? 3 : fmt == 2 ? 4 : 1;
            els[ne++] = { 9 + t, n == 1 ? 0x12 : n == 2 ? 0x22 : n == 3 ? 0x32 : 0x42, base, stride, off }; off += n * 4;
        }
        if (!stride) for (int i = 0; i < ne; i++) els[i].stride = off;
    }
    UINT mask = 0; for (int i = 0; i < ne; i++) mask |= 1u << els[i].reg;
    UINT nregs = 0; for (int r = 0; r < 16; r++) if (mask & (1u << r)) nregs++;
    UINT stride = nregs * 16;
    if (!stride) return false;
    UINT bytes = stride * count;
    if (bytes > DVB_SIZE) return false;
    DWORD flags = D3DLOCK_NOOVERWRITE;
    if (g_dvb_pos + bytes > DVB_SIZE) { g_dvb_pos = 0; flags = D3DLOCK_DISCARD; }
    g_dvb_pos = (g_dvb_pos + stride - 1) / stride * stride;
    if (g_dvb_pos + bytes > DVB_SIZE) { g_dvb_pos = 0; flags = D3DLOCK_DISCARD; }
    float *dst;
    if (FAILED(g_dvb->Lock(g_dvb_pos, bytes, (void **)&dst, flags))) return false;
    int slot[16]; UINT k = 0; for (int r = 0; r < 16; r++) if (mask & (1u << r)) slot[r] = k++;
    /* The Xbox addresses linear textures in texels. The generated pixel shaders scale the coordinates (d3d_psh.cpp);
     * D3D9's fixed function has no shader, so scale them here. Texture coordinate set t belongs to stage t. */
    float tex_scale[4][2]; bool scale_tex = false;
    if (!g_pshader && (!vs || vs->program.empty())) for (int t = 0; t < 4; t++) {
        DWORD sz = g_textures[t] ? g_textures[t]->Size : 0;
        tex_scale[t][0] = sz ? 1.0f / ((sz & 0xFFF) + 1) : 1.0f; tex_scale[t][1] = sz ? 1.0f / (((sz >> 12) & 0xFFF) + 1) : 1.0f;
        if (sz) scale_tex = true;
    }
    __try {
        for (UINT v = 0; v < count; v++) {
            float *o = dst + v * nregs * 4;
            for (int i = 0; i < ne; i++) {
                float *d = o + slot[els[i].reg] * 4;
                vtype_read(els[i].xtype, els[i].base + (size_t)(first + v) * els[i].stride + els[i].offset, d);
                if (scale_tex && els[i].reg >= 9 && els[i].reg < 13) { d[0] *= tex_scale[els[i].reg - 9][0]; d[1] *= tex_scale[els[i].reg - 9][1]; }
                if (els[i].reg == 0 && !vs && (g_vshader & 0xE) == 4 && (g_rscale != 1.0f || g_rscale_x != 1.0f || g_pillar_active)) { if (g_pillar_active) d[0] = (d[0] - g_pb_x0) * g_pb_k; d[0] *= g_rscale_x; d[1] *= g_rscale; }
            }
        }
    } __except (1) { LOG("vertex read fault"); }
    g_dvb->Unlock();
    *vb_off = g_dvb_pos; *out_stride = stride; g_dvb_pos += bytes;
    g_conv_regs = mask;
    return true;
}

static std::unordered_map<UINT, IDirect3DVertexDeclaration9 *> g_decl_cache;

static void safe_copy(void *d, const void *s, size_t n) { __try { memcpy(d, s, n); } __except (1) { } }

/* Native D3D9 type for an Xbox vertex type, or -1 if it needs conversion */
static int d3d9_vtype(int t) {
    switch (t) {
    case 0x12: return D3DDECLTYPE_FLOAT1; case 0x22: return D3DDECLTYPE_FLOAT2; case 0x32: return D3DDECLTYPE_FLOAT3; case 0x42: return D3DDECLTYPE_FLOAT4;
    case 0x40: return D3DDECLTYPE_D3DCOLOR; case 0x25: return D3DDECLTYPE_SHORT2; case 0x45: return D3DDECLTYPE_SHORT4;
    case 0x21: return D3DDECLTYPE_SHORT2N; case 0x41: return D3DDECLTYPE_SHORT4N; case 0x44: return D3DDECLTYPE_UBYTE4N;
    }
    return -1;
}
static std::unordered_map<std::string, IDirect3DVertexDeclaration9 *> g_rawdecl_cache;

/* Copy the referenced vertex range of each Xbox stream as-is and describe it with a matching D3D9
 * declaration (TEXCOORDn per Xbox register). Returns false if a type needs conversion. */
static bool upload_raw(XVShader *vs, UINT first, UINT count, const uint8_t *up_data, UINT up_stride) {
    for (auto &e : vs->elems) if (d3d9_vtype(e.xtype) < 0) return false;
    if (vs->elems.empty()) return false;
    D3DVERTEXELEMENT9 el[18]; int n = 0; std::string sig;
    int stream_slot[16]; for (int i = 0; i < 16; i++) stream_slot[i] = -1;
    int nslots = 0;
    for (auto &e : vs->elems) {
        if (up_data && e.stream != 0) continue;
        if (stream_slot[e.stream] < 0) stream_slot[e.stream] = nslots++;
        int slot = stream_slot[e.stream];
        el[n++] = { (WORD)slot, (WORD)e.offset, (BYTE)d3d9_vtype(e.xtype), D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, (BYTE)e.reg };
        char b[32]; sprintf(b, "%d.%d.%d.%d|", slot, e.offset, e.xtype, e.reg); sig += b;
        if (n >= 16) break;
    }
    el[n] = D3DDECL_END();
    /* reserve space for every stream first: a DISCARD between two streams of the same draw would
     * invalidate the stream already written (garbage vertices) */
    const uint8_t *sbase[16]; UINT sstride[16], sbytes[16], total = 0;
    for (int s = 0; s < 16; s++) if (stream_slot[s] >= 0) {
        if (up_data) { sbase[s] = up_data; sstride[s] = up_stride; }
        else { if (!g_streams[s].vb) return false; sbase[s] = (const uint8_t *)XBOX_PTR(mm_phys_to_virt(g_streams[s].vb->Data)); sstride[s] = g_streams[s].stride; }
        sbytes[s] = sstride[s] ? sstride[s] * count : 64;
        total += (sbytes[s] + 15) & ~15u;
    }
    if (total > DVB_SIZE) return false;
    DWORD flags = D3DLOCK_NOOVERWRITE;
    UINT pos = (g_dvb_pos + 15) & ~15u;
    if (pos + total > DVB_SIZE) { pos = 0; flags = D3DLOCK_DISCARD; }
    uint8_t *dst;
    if (FAILED(g_dvb->Lock(pos, total, (void **)&dst, flags))) return false;
    UINT off = 0;
    for (int s = 0; s < 16; s++) if (stream_slot[s] >= 0) {
        safe_copy(dst + off, sbase[s] + (size_t)first * sstride[s], sbytes[s]);
        g_dev->SetStreamSource(stream_slot[s], g_dvb, pos + off, sstride[s]);
        off += (sbytes[s] + 15) & ~15u;
    }
    g_dvb->Unlock();
    g_dvb_pos = pos + total;
    for (int s = nslots; s < 8; s++) g_dev->SetStreamSource(s, NULL, 0, 0);
    auto it = g_rawdecl_cache.find(sig);
    IDirect3DVertexDeclaration9 *d;
    if (it == g_rawdecl_cache.end()) { d = nullptr; if (FAILED(g_dev->CreateVertexDeclaration(el, &d))) LOG("raw decl failed %s", sig.c_str()); g_rawdecl_cache[sig] = d; }
    else d = it->second;
    if (!d) return false;
    g_dev->SetVertexDeclaration(d);
    return true;
}
static IDirect3DVertexDeclaration9 *decl_for(UINT mask, int programmable, DWORD fvf) {
    UINT key = mask | (programmable ? 0x10000 : 0) | ((fvf & 0xE) == 4 ? 0x20000 : 0);
    auto it = g_decl_cache.find(key);
    if (it != g_decl_cache.end()) return it->second;
    D3DVERTEXELEMENT9 el[18]; int n = 0; WORD off = 0;
    for (int r = 0; r < 16; r++) if (mask & (1u << r)) {
        BYTE usage, idx;
        if (programmable) { usage = D3DDECLUSAGE_TEXCOORD; idx = (BYTE)r; }
        else { ffp_usage(r, &usage, &idx); if (r == 0 && (key & 0x20000)) usage = D3DDECLUSAGE_POSITIONT; }
        BYTE type = D3DDECLTYPE_FLOAT4;
        if (!programmable) {
            if (usage == D3DDECLUSAGE_POSITION || usage == D3DDECLUSAGE_NORMAL) type = D3DDECLTYPE_FLOAT3;
            if (usage == D3DDECLUSAGE_FOG || usage == D3DDECLUSAGE_PSIZE || usage == D3DDECLUSAGE_BLENDWEIGHT) type = D3DDECLTYPE_FLOAT1;
        }
        el[n++] = { 0, off, type, D3DDECLMETHOD_DEFAULT, usage, idx }; off += 16;
    }
    el[n] = D3DDECL_END();
    IDirect3DVertexDeclaration9 *d = nullptr;
    if (FAILED(g_dev->CreateVertexDeclaration(el, &d))) LOG("CreateVertexDeclaration failed mask=%X", mask);
    g_decl_cache[key] = d;
    return d;
}

/* ---------------- draw ---------------- */
static int prim_to_d3d(DWORD xp, UINT n, D3DPRIMITIVETYPE *pt, UINT *pc) {
    switch (xp) {
    case 1: *pt = D3DPT_POINTLIST; *pc = n; return 1;
    case 2: *pt = D3DPT_LINELIST; *pc = n / 2; return 1;
    case 4: *pt = D3DPT_LINESTRIP; *pc = n ? n - 1 : 0; return 1;
    case 5: *pt = D3DPT_TRIANGLELIST; *pc = n / 3; return 1;
    case 6: *pt = D3DPT_TRIANGLESTRIP; *pc = n >= 2 ? n - 2 : 0; return 1;
    case 7: *pt = D3DPT_TRIANGLEFAN; *pc = n >= 2 ? n - 2 : 0; return 1;
    }
    return 0;   /* quads / loops / polygons need index conversion */
}

void psh_bind(int programmable_vs);

static void prepare_draw() {
    begin_scene();
    apply_render_states();
    apply_sampler_states(1);
    for (int s = 0; s < 4; s++) g_dev->SetTexture(s, g_textures[s] ? xtex_get(g_textures[s]) : nullptr);
    if (g_pillar_active) { static int nl; if (nl++ < 3) { D3DVIEWPORT9 cv; g_dev->GetViewport(&cv); LOG("fill-4:3 draw: d3d viewport %lu,%lu %lux%lu", cv.X, cv.Y, cv.Width, cv.Height); } }
    XVShader *vs = cur_vs();
    int programmable = vs && !vs->program.empty();
    if (programmable) {
        IDirect3DVertexShader9 *v = vsh_compile(vs);
        g_dev->SetVertexShader(v);
        if (g_vsc_dirty) { g_dev->SetVertexShaderConstantF(0, &g_vsc[0][0], 192); g_vsc_dirty = 0; }
        g_dev->SetVertexShaderConstantF(192, &g_vdef[0][0], 16);
        g_dev->SetVertexShaderConstantF(208, g_vp_scale, 1); g_dev->SetVertexShaderConstantF(209, g_vp_off, 1);
    } else {
        g_dev->SetVertexShader(nullptr);
        for (int i = 0; i < 10; i++) {
            static const D3DTRANSFORMSTATETYPE m[] = { D3DTS_VIEW, D3DTS_PROJECTION, D3DTS_TEXTURE0, D3DTS_TEXTURE1, D3DTS_TEXTURE2, D3DTS_TEXTURE3,
                D3DTS_WORLD, D3DTS_WORLD1, D3DTS_WORLD2, D3DTS_WORLD3 };
            g_dev->SetTransform(m[i], &g_xforms[i]);
        }
    }
    psh_bind(programmable);
    static int nodepth = -1; if (nodepth < 0) nodepth = ini_int(L"debug", L"nodepth", 0);
    if (nodepth) { g_dev->SetRenderState(D3DRS_ZENABLE, FALSE); g_dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE); g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE); g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE); g_rs_valid = 0; }
}

/* Build a list of indices (rebased) for primitive types D3D9 lacks */
static void convert_prim(DWORD xp, const std::vector<UINT> &in, std::vector<UINT> &out, D3DPRIMITIVETYPE *pt) {
    out.clear();
    size_t n = in.size();
    switch (xp) {
    case 8: for (size_t i = 0; i + 3 < n; i += 4) { out.insert(out.end(), { in[i], in[i + 1], in[i + 2], in[i], in[i + 2], in[i + 3] }); } *pt = D3DPT_TRIANGLELIST; break;
    case 9: for (size_t i = 0; i + 3 < n; i += 2) { out.insert(out.end(), { in[i], in[i + 1], in[i + 3], in[i], in[i + 3], in[i + 2] }); } *pt = D3DPT_TRIANGLELIST; break;
    case 10: for (size_t i = 1; i + 1 < n; i++) { out.insert(out.end(), { in[0], in[i], in[i + 1] }); } *pt = D3DPT_TRIANGLELIST; break;
    case 3: for (size_t i = 0; i < n; i++) { out.push_back(in[i]); out.push_back(in[(i + 1) % n]); } *pt = D3DPT_LINELIST; break;
    case 1: out = in; *pt = D3DPT_POINTLIST; break;
    case 2: out = in; *pt = D3DPT_LINELIST; break;
    case 4: for (size_t i = 0; i + 1 < n; i++) { out.push_back(in[i]); out.push_back(in[i + 1]); } *pt = D3DPT_LINELIST; break;
    case 5: out = in; *pt = D3DPT_TRIANGLELIST; break;
    case 6: for (size_t i = 0; i + 2 < n; i++) { if (i & 1) out.insert(out.end(), { in[i + 1], in[i], in[i + 2] }); else out.insert(out.end(), { in[i], in[i + 1], in[i + 2] }); } *pt = D3DPT_TRIANGLELIST; break;
    case 7: for (size_t i = 1; i + 1 < n; i++) out.insert(out.end(), { in[0], in[i], in[i + 1] }); *pt = D3DPT_TRIANGLELIST; break;
    }
}

static void draw_common(DWORD xprim, UINT first, UINT count, const WORD *indices, UINT icount, const uint8_t *up, UINT up_stride) {
    if (!g_dev) return;
    EnterCriticalSection(&g_d3d_cs);
    prepare_draw();
    XVShader *vs = cur_vs();
    UINT vmin = first, vmax = first + count - 1;
    if (indices) {
        vmin = 0xFFFFFFFF; vmax = 0;
        for (UINT i = 0; i < icount; i++) { UINT x = indices[i]; if (x < vmin) vmin = x; if (x > vmax) vmax = x; }
        if (!icount) { LeaveCriticalSection(&g_d3d_cs); return; }
    }
    UINT nverts = vmax - vmin + 1, vb_off = 0, stride = 0;
    int programmable = vs && !vs->program.empty();
    bool raw = programmable && !g_log_draws && upload_raw(vs, vmin, nverts, up, up_stride);
    if (!raw) {
        if (!upload_vertices(vs, vmin, nverts, &vb_off, &stride, up, up_stride)) { LeaveCriticalSection(&g_d3d_cs); return; }
        for (int s = 1; s < 8; s++) g_dev->SetStreamSource(s, NULL, 0, 0);
    }
    if (g_log_draws) {
        float *v0 = nullptr; g_dvb->Lock(vb_off, stride * nverts, (void **)&v0, D3DLOCK_READONLY);
        LOG("draw prim=%lu n=%u idx=%u vs=%08lX(%s %d inst, regs %X) ps=%08lX tex=%p,%p rt=%08lX vp=%lu,%lu %lux%lu v0=(%.2f %.2f %.2f %.2f) blend=%lu src=%lX dst=%lX atest=%lu z=%lu cull=%lX cw=%lX",
            xprim, nverts, icount, g_vshader, vs ? (programmable ? "prog" : "ffdecl") : "fvf", vs ? (int)vs->program.size() / 4 : 0, g_conv_regs,
            g_pshader, g_textures[0], g_textures[1], g_cur_rt ? g_cur_rt->Data : 0, g_vp.X, g_vp.Y, g_vp.Width, g_vp.Height,
            v0 ? v0[0] : 0, v0 ? v0[1] : 0, v0 ? v0[2] : 0, v0 ? v0[3] : 0, XD3D_RENDERSTATE[XRS_ALPHABLENDENABLE], XD3D_RENDERSTATE[XRS_SRCBLEND],
            XD3D_RENDERSTATE[XRS_DESTBLEND], XD3D_RENDERSTATE[XRS_ALPHATESTENABLE], XD3D_RENDERSTATE[XRS_ZENABLE], XD3D_RENDERSTATE[XRS_CULLMODE], XD3D_RENDERSTATE[XRS_COLORWRITEENABLE]);
        if (v0) { char line[900]; int k = 0; for (UINT j = 0; j < stride / 4 && j < 32; j++) k += sprintf(line + k, "%s%.3f", (j % 4) ? "," : " | ", v0[j]); LOG("   v[0]:%s", line); }
        g_dvb->Unlock(); v0 = nullptr;
        for (int ts = 1; ts < 4; ts++) if (g_textures[ts]) { XPixC *t = g_textures[ts]; LOG("   tex%d Data=%08lX Format=%08lX Size=%08lX fmt=%s rt=%d", ts, t->Data, t->Format, t->Size, xfmt_name(XFMT_FORMAT(t->Format)), rt_find(t->Data) != nullptr); }
        if (g_textures[0]) { XPixC *t = g_textures[0]; LOG("   tex0 Data=%08lX Format=%08lX Size=%08lX fmt=%s rt=%d", t->Data, t->Format, t->Size, xfmt_name(XFMT_FORMAT(t->Format)), rt_find(t->Data) != nullptr); }
        { extern int g_last_ps_idx; LOG("   ps file #%d", g_last_ps_idx); }
        { const DWORD *r = XD3D_RENDERSTATE; LOG("   zfunc=%lX zwrite=%lu solidoff=%lu slope=%f zoff=%f zbias=%lu stencil=%lu afunc=%lX aref=%lX", r[XRS_ZFUNC], r[XRS_ZWRITEENABLE], r[XRS_SOLIDOFFSETENABLE], dw2f(r[XRS_POLYGONOFFSETZSLOPESCALE]), dw2f(r[XRS_POLYGONOFFSETZOFFSET]), r[XRS_ZBIAS], r[XRS_STENCILENABLE], r[XRS_ALPHAFUNC], r[XRS_ALPHAREF]); }
        if (g_pshader) { XPixelShader *pp = (XPixelShader *)(uintptr_t)g_pshader; const DWORD *r = XD3D_RENDERSTATE; LOG("   PS maps c0=%08lX c1=%08lX fin=%08lX  C0[3]=%08lX C1[3]=%08lX", pp->def[57], pp->def[58], pp->def[59], r[XRS_PSCONSTANT0_0 + 3], r[XRS_PSCONSTANT1_0 + 3]); }
        if (g_pshader) { const DWORD *r = XD3D_RENDERSTATE; LOG("   PS rgbin0=%08lX ain0=%08lX rgbout0=%08lX aout0=%08lX cnt=%08lX finABCD=%08lX finEFG=%08lX texm=%08lX", r[34], r[0], r[45], r[26], r[53], r[8], r[9], r[136]); }
        if (vs) { char line[600]; int k = 0; for (auto &e : vs->elems) k += sprintf(line + k, "[s%d o%d r%d t%02X] ", e.stream, e.offset, e.reg, e.xtype); LOG("   decl: %s strides: %u %u", line, g_streams[0].stride, g_streams[1].stride); }
        if (v0) { char line[900]; int k = 0; for (UINT j = 0; j < stride / 4 && j < 32; j++) k += sprintf(line + k, "%s%.3f", (j % 4) ? "," : " | ", v0[j]); LOG("   v[0]:%s", line); }
        LOG("   c96=%.2f %.2f %.2f %.2f c99=%.2f %.2f %.2f %.2f c100=%.2f %.2f %.2f %.2f", g_vsc[96][0], g_vsc[96][1], g_vsc[96][2], g_vsc[96][3], g_vsc[99][0], g_vsc[99][1], g_vsc[99][2], g_vsc[99][3], g_vsc[100][0], g_vsc[100][1], g_vsc[100][2], g_vsc[100][3]);
    }
    if (!raw) {
        g_dev->SetVertexDeclaration(decl_for(g_conv_regs, programmable, vs ? 0 : g_vshader));
        g_dev->SetStreamSource(0, g_dvb, vb_off, stride);
    }
    D3DPRIMITIVETYPE pt; UINT pc;
    if (!indices && prim_to_d3d(xprim, count, &pt, &pc)) {
        if (pc) { HRESULT hr = g_dev->DrawPrimitive(pt, 0, pc); if (g_log_draws) LOG("   DrawPrimitive hr=%08lX", hr); }
    } else {
        std::vector<UINT> in, out;
        if (indices) { in.resize(icount); for (UINT i = 0; i < icount; i++) in[i] = indices[i] - vmin; }
        else { in.resize(count); for (UINT i = 0; i < count; i++) in[i] = i; }
        if (indices && prim_to_d3d(xprim, icount, &pt, &pc)) out = in;
        else convert_prim(xprim, in, out, &pt);
        UINT n = (UINT)out.size(); UINT bytes = n * 2;
        if (n && bytes < DIB_SIZE) {
            DWORD fl = D3DLOCK_NOOVERWRITE;
            if (g_dib_pos + bytes > DIB_SIZE) { g_dib_pos = 0; fl = D3DLOCK_DISCARD; }
            WORD *ib;
            if (SUCCEEDED(g_dib->Lock(g_dib_pos, bytes, (void **)&ib, fl))) {
                for (UINT i = 0; i < n; i++) ib[i] = (WORD)out[i];
                g_dib->Unlock();
                g_dev->SetIndices(g_dib);
                UINT p = pt == D3DPT_TRIANGLELIST ? n / 3 : pt == D3DPT_LINELIST ? n / 2 : pt == D3DPT_POINTLIST ? n : pt == D3DPT_TRIANGLESTRIP || pt == D3DPT_TRIANGLEFAN ? n - 2 : n - 1;
                HRESULT hr = g_dev->DrawIndexedPrimitive(pt, 0, 0, nverts, g_dib_pos / 2, p);
                if (g_log_draws) { IDirect3DVertexShader9 *cv = 0; IDirect3DPixelShader9 *cp = 0; g_dev->GetVertexShader(&cv); g_dev->GetPixelShader(&cp);
                    LOG("   DrawIndexedPrimitive hr=%08lX n=%u prims=%u vs=%p ps=%p", hr, n, p, cv, cp); if (cv) cv->Release(); if (cp) cp->Release(); }
                g_dib_pos += bytes;
            }
        }
    }
    g_draws_frame++;
    LeaveCriticalSection(&g_d3d_cs);
}

/* ================= exported Xbox API ================= */
#define API extern "C" static
#define STDC __stdcall

/* ---- render states ---- */
static void rs_set(int idx, DWORD v) { XD3D_RENDERSTATE[idx] = v; }
#define RS_SETTER(name, idx) static void STDC name(DWORD v) { rs_set(idx, v); }
RS_SETTER(SetRenderState_PSTextureModes, XRS_PSTEXTUREMODES)
RS_SETTER(SetRenderState_EdgeAntiAlias, XRS_EDGEANTIALIAS)
RS_SETTER(SetRenderState_ShadowFunc, XRS_SHADOWFUNC)
RS_SETTER(SetRenderState_FogColor, XRS_FOGCOLOR)
RS_SETTER(SetRenderState_CullMode, XRS_CULLMODE)
RS_SETTER(SetRenderState_FrontFace, XRS_FRONTFACE)
RS_SETTER(SetRenderState_NormalizeNormals, XRS_NORMALIZENORMALS)
RS_SETTER(SetRenderState_TextureFactor, XRS_TEXTUREFACTOR)
RS_SETTER(SetRenderState_LineWidth, XRS_LINEWIDTH)
RS_SETTER(SetRenderState_Dxt1NoiseEnable, XRS_DXT1NOISEENABLE)
/* as the XDK does it: ZBias v becomes polygon offset (slope -v/4, offset -v) on all fill modes (character shadows use 4) */
static void STDC SetRenderState_ZBias(DWORD v) {
    float f = -(float)(int)v, sl = f * 0.25f; int on = v != 0;
    rs_set(XRS_POLYGONOFFSETZSLOPESCALE, *(DWORD *)&sl); rs_set(XRS_POLYGONOFFSETZOFFSET, *(DWORD *)&f);
    rs_set(XRS_POINTOFFSETENABLE, on); rs_set(XRS_WIREFRAMEOFFSETENABLE, on); rs_set(XRS_SOLIDOFFSETENABLE, on); rs_set(XRS_ZBIAS, v);
}
RS_SETTER(SetRenderState_LogicOp, XRS_LOGICOP)
RS_SETTER(SetRenderState_FillMode, XRS_FILLMODE)
RS_SETTER(SetRenderState_BackFillMode, XRS_BACKFILLMODE)
RS_SETTER(SetRenderState_TwoSidedLighting, XRS_TWOSIDEDLIGHTING)
RS_SETTER(SetRenderState_VertexBlend, XRS_VERTEXBLEND)
RS_SETTER(SetRenderState_ZEnable, XRS_ZENABLE)
RS_SETTER(SetRenderState_StencilEnable, XRS_STENCILENABLE)
RS_SETTER(SetRenderState_StencilFail, XRS_STENCILFAIL)
RS_SETTER(SetRenderState_YuvEnable, XRS_YUVENABLE)
RS_SETTER(SetRenderState_OcclusionCullEnable, XRS_OCCLUSIONCULLENABLE)
RS_SETTER(SetRenderState_StencilCullEnable, XRS_STENCILCULLENABLE)
RS_SETTER(SetRenderState_RopZCmpAlwaysRead, XRS_ROPZCMPALWAYSREAD)
RS_SETTER(SetRenderState_RopZRead, XRS_ROPZREAD)
RS_SETTER(SetRenderState_DoNotCullUncompressed, XRS_DONOTCULLUNCOMPRESSED)
RS_SETTER(SetRenderState_MultiSampleMode, XRS_MULTISAMPLEMODE)
RS_SETTER(SetRenderState_MultiSampleRenderTargetMode, XRS_MULTISAMPLERENDERTARGETMODE)
RS_SETTER(SetRenderState_MultiSampleAntiAlias, XRS_MULTISAMPLEANTIALIAS)
RS_SETTER(SetRenderState_MultiSampleMask, XRS_MULTISAMPLEMASK)
RS_SETTER(SetRenderState_SampleAlpha, XRS_SAMPLEALPHA)

static void __fastcall SetRenderState_Simple(DWORD method, DWORD value) {
    const DWORD *enc = XD3D_SIMPLE_ENCODE;
    for (int i = XRS_ZFUNC; i < 92; i++) if (enc[i] == method) { XD3D_RENDERSTATE[i] = value; return; }
    static int warned; if (warned++ < 10) LOG("SetRenderState_Simple: unknown method %08lX = %08lX", method, value);
}
static void STDC SetRenderStateNotInline(DWORD state, DWORD value) { if (state < XRS_MAX) XD3D_RENDERSTATE[state] = value; }
static void STDC SetTextureState_TexCoordIndex(DWORD stage, DWORD v) { XD3D_TEXTURESTATE[stage * 32 + XTSS_TEXCOORDINDEX] = v; }
static void STDC SetTextureState_BumpEnv(DWORD stage, DWORD type, DWORD v) { if (type < 32) XD3D_TEXTURESTATE[stage * 32 + type] = v; }
static void STDC SetTextureState_BorderColor(DWORD stage, DWORD v) { XD3D_TEXTURESTATE[stage * 32 + XTSS_BORDERCOLOR] = v; }
static void STDC SetTextureState_ColorKeyColor(DWORD stage, DWORD v) { XD3D_TEXTURESTATE[stage * 32 + XTSS_COLORKEYCOLOR] = v; }
static void STDC SetTextureStageStateNotInline(DWORD stage, DWORD type, DWORD v) { if (stage < 4 && type < 32) XD3D_TEXTURESTATE[stage * 32 + type] = v; }

/* ---- vertex shaders ---- */
static HRESULT STDC CreateVertexShader(const DWORD *decl, const DWORD *func, DWORD *handle, DWORD usage) {
    XVShader *s = new XVShader(); s->magic = 0x56534858; s->vs = nullptr; s->reg_mask = 0; s->stream_count = 0;
    int stream = 0, offset = 0;
    for (int i = 0; decl && i < 256; i++) {
        DWORD t = decl[i];
        if (t == 0xFFFFFFFF) break;
        DWORD type = t >> 29;
        if (type == 1) { stream = t & 0xF; offset = 0; if (stream + 1 > s->stream_count) s->stream_count = stream + 1; }
        else if (type == 2) {
            if (t & 0x10000000) { /* skip */
                if (t & 0x08000000) offset += (t >> 16) & 0xFF;      /* SKIPBYTES */
                else offset += ((t >> 16) & 0xF) * 4;               /* SKIP dwords */
            } else {
                int reg = t & 0x1F, xt = (t >> 16) & 0xFF;
                s->elems.push_back({ stream, offset, reg, xt });
                s->reg_mask |= 1u << reg; offset += vtype_size(xt);
            }
        } else if (type == 4) { i += ((t >> 25) & 0xF) * 4; }   /* constant memory load: skip data */
    }
    if (func) {
        DWORD hdr = func[0]; int ninst = hdr >> 16;
        s->program.assign(func + 1, func + 1 + ninst * 4);
        (void)hdr;
    }
    *handle = (DWORD)(uintptr_t)s | 1;
    return 0;
}
static void STDC SetVertexShader(DWORD h) { g_vshader = h; }
static void STDC SetVertexShaderInput(DWORD h, DWORD count, void *inputs) { (void)h; (void)count; (void)inputs; }
static void STDC SetShaderConstantMode(DWORD m) { if (m != g_const_mode) LOG("SetShaderConstantMode(%lX)", m); g_const_mode = m; }
/* register is already 0..191 (shader c-96 == 0); the XDK also keeps a shadow copy at 0x180D50 */
#define XD3D_VSC_SHADOW ((float *)XBOX_PTR(ADDR_D3D_VSC_SHADOW))
static void vsc_set(int r, const float *d, int n) {
    if (g_log_draws) LOG("   vsc_set %d x%d (%.2f %.2f %.2f %.2f)", r, n, d[0], d[1], d[2], d[3]);
    for (int i = 0; i < n; i++, r++) if (r >= 0 && r < 192) { memcpy(g_vsc[r], d + i * 4, 16); memcpy(XD3D_VSC_SHADOW + r * 4, d + i * 4, 16); }
    g_vsc_dirty = 1;
}
static void __fastcall SetVertexShaderConstant1(int reg, const float *d) { vsc_set(reg, d, 1); }
static void __fastcall SetVertexShaderConstant4(int reg, const float *d) { vsc_set(reg, d, 4); }
/* NotInline / NotInlineFast take the size in DWORDs (the inline wrapper multiplies by 4) */
static void __fastcall SetVertexShaderConstantNotInline(int reg, const float *d, DWORD ndw) {
    int full = (int)(ndw / 4); vsc_set(reg, d, full);
    if (ndw & 3) { int r = reg + full; if (r >= 0 && r < 192) { memcpy(g_vsc[r], d + full * 4, (ndw & 3) * 4); memcpy(XD3D_VSC_SHADOW + r * 4, d + full * 4, (ndw & 3) * 4); } }
}
static void STDC SetStreamSource(DWORD n, XRes *vb, DWORD stride) { if (n < 16) { g_streams[n].vb = vb; g_streams[n].stride = stride; } }

/* ---- transforms ---- */
static void STDC SetTransform(DWORD st, const D3DMATRIX *m) { if (st < 10) g_xforms[st] = *m; }
static void STDC GetTransform(DWORD st, D3DMATRIX *m) { if (st < 10) *m = g_xforms[st]; }
static void STDC SetModelView(const D3DMATRIX *mv, const D3DMATRIX *imv, const D3DMATRIX *comp) {}
static void STDC GetProjectionViewportMatrix(D3DMATRIX *m) {
    /* projection * viewport transform (Xbox screen space) */
    D3DMATRIX vpm = {}; float hw = g_vp.Width * 0.5f, hh = g_vp.Height * 0.5f;
    vpm._11 = hw; vpm._22 = -hh; vpm._33 = 16777215.0f * (g_vp.MaxZ - g_vp.MinZ); vpm._41 = g_vp.X + hw; vpm._42 = g_vp.Y + hh; vpm._43 = 16777215.0f * g_vp.MinZ; vpm._44 = 1;
    const D3DMATRIX &p = g_xforms[1]; D3DMATRIX r;
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) { float s = 0; for (int k = 0; k < 4; k++) s += p.m[i][k] * vpm.m[k][j]; r.m[i][j] = s; }
    *m = r;
}

/* ---- viewport ---- */
/* "fill the screen": draws through the centred 4:3 viewport of the back buffer are stretched to the full width as
 * they are rendered (the D3D9 viewport is widened; shader and fixed-function positions follow it, pre-transformed
 * vertices and scissor rects are remapped), so the frame itself - and any snapshot the title takes of it - is 16:9 */
static void note_pillarbox() {
    g_pillar_active = g_widescreen && g_cfg.stretch43 && g_cur_rt && (g_cur_rt == &g_backbuf || g_cur_rt->Data == g_backbuf.Data) &&
                      g_vp.X > 0 && g_vp.Y == 0 && g_vp.Height == g_bb_h && g_vp.X * 2 + g_vp.Width == g_bb_w;
    if (g_pillar_active) { g_pb_x0 = (float)g_vp.X; g_pb_k = (float)g_bb_w / (float)g_vp.Width; } else { g_pb_x0 = 0; g_pb_k = 1.0f; }
}
static void update_viewport() {
    note_pillarbox();
    D3DVIEWPORT9 v = { (DWORD)(g_vp.X * g_rscale_x), (DWORD)(g_vp.Y * g_rscale), (DWORD)(g_vp.Width * g_rscale_x), (DWORD)(g_vp.Height * g_rscale), g_vp.MinZ, g_vp.MaxZ };
    if (g_pillar_active) { v.X = 0; v.Width = (DWORD)(g_bb_w * g_rscale_x); }
    { static int was; if (g_dev && (was || g_pillar_active) && g_sc_on) { EnterCriticalSection(&g_d3d_cs); apply_scissor(); LeaveCriticalSection(&g_d3d_cs); } was = g_pillar_active; }
    if (g_dev) { EnterCriticalSection(&g_d3d_cs); g_dev->SetViewport(&v); LeaveCriticalSection(&g_d3d_cs); }
    /* XDK keeps the viewport transform in vertex constants c[-38] (scale) and c[-37] (offset) */
    float hw = g_vp.Width * 0.5f, hh = g_vp.Height * 0.5f, zs = 16777215.0f;
    float sc[4] = { hw, -hh, zs * (g_vp.MaxZ - g_vp.MinZ), 0 }, of[4] = { g_vp.X + hw, g_vp.Y + hh, zs * g_vp.MinZ, 0 };
    memcpy(g_vp_scale, sc, 16); memcpy(g_vp_off, of, 16);
    if (g_const_mode == 0) { memcpy(g_vsc[58], sc, 16); memcpy(g_vsc[59], of, 16); g_vsc_dirty = 1; }   /* reserved only in 96-constant mode */
}
static void STDC SetViewport(const DWORD *vp) {
    g_vp.X = vp[0]; g_vp.Y = vp[1]; g_vp.Width = vp[2]; g_vp.Height = vp[3]; g_vp.MinZ = dw2f(vp[4]); g_vp.MaxZ = dw2f(vp[5]);
    { static int dbg = -1; if (dbg < 0) dbg = ini_int(L"debug", L"log_viewports", 0);
      if (dbg) { static DWORD seen[64][4]; static int ns; int f = 0; for (int i = 0; i < ns; i++) if (!memcmp(seen[i], vp, 16)) f = 1;
                 if (!f && ns < 64) { memcpy(seen[ns++], vp, 16); LOG("viewport %lu,%lu %lux%lu ret=%08lX", vp[0], vp[1], vp[2], vp[3], (DWORD)(uintptr_t)_ReturnAddress()); } } }
    update_viewport();
}
static void STDC GetViewportOffsetAndScale(float *off, float *scale) { memcpy(off, g_vsc[59], 16); memcpy(scale, g_vsc[58], 16); }
static void apply_scissor() {   /* the title's scissor rect, following the 4:3 fill stretch (identity otherwise) */
    if (!g_dev) return;
    if (!g_sc_on) { g_dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE); return; }
    float l = (g_sc_raw.left - g_pb_x0) * g_pb_k, rr = (g_sc_raw.right - g_pb_x0) * g_pb_k;
    if (g_pillar_active && g_sc_raw.left <= (LONG)g_pb_x0 + 1 && g_sc_raw.right >= (LONG)(g_bb_w - g_pb_x0) - 1) { l = 0; rr = (float)g_bb_w; }
    RECT s = { (LONG)(l * g_rscale_x), (LONG)(g_sc_raw.top * g_rscale), (LONG)(rr * g_rscale_x), (LONG)(g_sc_raw.bottom * g_rscale) };
    g_dev->SetScissorRect(&s); g_dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
}
static void STDC SetScissors(DWORD count, BOOL excl, const RECT *r) {
    if (!g_dev) return;
    { static int nl; if (g_verbose && nl++ < 20) LOG("SetScissors n=%lu excl=%d %ld,%ld-%ld,%ld", count, excl, r ? r->left : 0, r ? r->top : 0, r ? r->right : 0, r ? r->bottom : 0); }
    EnterCriticalSection(&g_d3d_cs);
    g_sc_on = count && !excl; if (g_sc_on) g_sc_raw = *r;
    apply_scissor();
    LeaveCriticalSection(&g_d3d_cs);
}
static void STDC SetScreenSpaceOffset(float x, float y) {}

/* ---- textures / resources ---- */
static void STDC SetTexture(DWORD stage, XPixC *t) { if (stage < 4) g_textures[stage] = t; }

static XPixC *new_pixc(DWORD type) { XSurf *s = (XSurf *)calloc(1, sizeof(XSurf)); s->Common = 1 | type | XCOMMON_D3DCREATED; return (XPixC *)s; }

static XPixC *STDC CreateTexture2(UINT w, UINT h, UINT d, UINT levels, DWORD usage, DWORD fmt, DWORD rtype) {
    int lin = (fmt >= 0x10 && fmt <= 0x20 && fmt != 0x19 && fmt != 0x1A) || fmt == 0x24 || fmt == 0x25 || (fmt >= 0x2E && fmt <= 0x31) || fmt == 0x35 || fmt == 0x36 || fmt == 0x37 || fmt >= 0x3F;
    int cube = rtype == 5, vol = rtype == 4;
    XPixC *t = new_pixc(XCOMMON_TYPE_TEXTURE);
    auto lg = [](UINT v) { UINT l = 0; while ((1u << l) < v) l++; return l; };
    if (lin) {
        UINT bpp = (fmt == 0x13 || fmt == 0x1B || fmt == 0x1F) ? 1 : (fmt == 0x12 || fmt == 0x1E || fmt == 0x2E || fmt == 0x2F || fmt == 0x36 || fmt >= 0x3F) ? 4 : 2;
        UINT pitch = (w * bpp + 63) & ~63u;
        t->Format = 1 | (2 << 4) | (fmt << 8) | (1 << 16);
        t->Size = (w - 1) | ((h - 1) << 12) | ((pitch / 64 - 1) << 24);
        levels = 1;
    } else {
        if (!levels) { levels = 1; UINT m = w > h ? w : h; while ((1u << (levels - 1)) < m) levels++; }
        t->Format = 1 | (cube ? 4 : 0) | ((vol ? 3 : 2) << 4) | (fmt << 8) | (levels << 16) | (lg(w) << 20) | (lg(h) << 24) | (lg(d ? d : 1) << 28);
        t->Size = 0;
    }
    TexInfo ti; xtex_info(t->Format, t->Size, &ti);
    UINT bytes = cube ? xtex_level_offset(ti, 0, 6) : xtex_level_offset(ti, ti.levels, 0);
    void *mem = mm_alloc_contiguous(bytes ? bytes : 64, 0x1000);
    t->Data = mm_virt_to_phys((uint32_t)(uintptr_t)mem);
    if (0) LOG("CreateTexture2 %ux%ux%u lv=%u usage=%lX fmt=%s type=%lu -> Data=%08lX", w, h, d, levels, usage, xfmt_name(fmt), rtype, t->Data);
    return t;
}
static XSurf *STDC GetSurfaceLevel2(XPixC *t, UINT level) {
    XSurf *s = (XSurf *)new_pixc(XCOMMON_TYPE_SURFACE);
    TexInfo ti; xtex_info(t->Format, t->Size, &ti);
    s->Data = t->Data + xtex_level_offset(ti, level, 0);
    s->Size = t->Size;
    UINT w = ti.w >> level, h = ti.h >> level; if (!w) w = 1; if (!h) h = 1;
    auto lg = [](UINT v) { UINT l = 0; while ((1u << l) < v) l++; return l; };
    s->Format = (t->Format & 0x0000FFFF & ~4u) | (1 << 16) | (t->Size ? (t->Format & 0x0FF00000) : ((lg(w) << 20) | (lg(h) << 24)));
    s->Format = (s->Format & ~0xF0u) | (2 << 4);
    s->Parent = t;
    return s;
}
static void readback_if_rt(XPixC *p, UINT level);
uint64_t xtex_mem_hash(XPixC *p);
static void lock_common(XPixC *p, UINT level, D3DLOCKED_RECT *lr, const RECT *rc) {
    readback_if_rt(p, level);
    TexInfo ti; xtex_info(p->Format, p->Size, &ti);
    uint8_t *base = (uint8_t *)XBOX_PTR(mm_phys_to_virt(p->Data)) + xtex_level_offset(ti, level, 0);
    UINT w = ti.w >> level; if (!w) w = 1;
    UINT pitch = ti.linear ? ti.pitch : ti.compressed ? ((w + 3) / 4) * (ti.bpp == 4 ? 8 : 16) : w * ti.bpp / 8;
    if (rc && (ti.linear || ti.compressed)) base += (ti.compressed ? rc->top / 4 : rc->top) * pitch + (rc->left * (int)ti.bpp / 8) * (ti.compressed ? 4 : 1);
    lr->pBits = base; lr->Pitch = pitch;
    xtex_mark_dirty(p->Data);
}
static void STDC Texture_LockRect(XPixC *t, UINT level, D3DLOCKED_RECT *lr, const RECT *rc, DWORD fl) { lock_common(t, level, lr, rc); static int nl; if (g_log_draws && nl++ < 20) LOG("Texture_LockRect %08lX fmt=%08lX lv=%u -> %p pitch %d", t->Data, t->Format, level, lr->pBits, lr->Pitch); }
static void readback_rt(XSurf *s);
static void STDC Surface_LockRect(XSurf *s, D3DLOCKED_RECT *lr, const RECT *rc, DWORD fl) { if (s == &g_backbuf) readback_rt(s); lock_common((XPixC *)s, 0, lr, rc); }
static void STDC Surface_GetDesc(XSurf *s, DWORD *desc) {
    UINT w, h; surf_dims((XPixC *)s, &w, &h);
    TexInfo ti; xtex_info(s->Format, s->Size, &ti);
    desc[0] = XFMT_FORMAT(s->Format); desc[1] = 1 /* D3DRTYPE_SURFACE */; desc[2] = 0; desc[3] = xtex_level_size(ti, 0); desc[4] = 0; desc[5] = w; desc[6] = h;
}
static void STDC Get2DSurfaceDesc(XPixC *p, UINT level, DWORD *desc) {
    TexInfo ti; xtex_info(p->Format, p->Size, &ti);
    UINT w = ti.w >> level, h = ti.h >> level; if (!w) w = 1; if (!h) h = 1;
    desc[0] = XFMT_FORMAT(p->Format); desc[1] = ((p->Common & XCOMMON_TYPE_MASK) == XCOMMON_TYPE_SURFACE) ? 1 : 3; desc[2] = 0;
    desc[3] = xtex_level_size(ti, level); desc[4] = 0; desc[5] = w; desc[6] = h;
}
static void STDC Lock2DSurface(XPixC *p, DWORD face, UINT level, D3DLOCKED_RECT *lr, const RECT *rc, DWORD fl) {
    lock_common(p, level, lr, rc);
    if (face) { TexInfo ti; xtex_info(p->Format, p->Size, &ti); lr->pBits = (uint8_t *)lr->pBits + xtex_level_offset(ti, 0, face); }
}
static XRes *STDC CreateVertexBuffer2(UINT len) {
    XRes *r = (XRes *)calloc(1, sizeof(XRes)); r->Common = 1 | XCOMMON_TYPE_VB | XCOMMON_D3DCREATED;
    r->Data = mm_virt_to_phys((uint32_t)(uintptr_t)mm_alloc_contiguous(len, 0x1000));
    return r;
}
static void *STDC VertexBuffer_Lock2(XRes *vb, DWORD fl) { return XBOX_PTR(mm_phys_to_virt(vb->Data)); }
static void *STDC Palette_Lock2(XRes *p, DWORD fl) { return XBOX_PTR(mm_phys_to_virt(p->Data)); }
static ULONG STDC Resource_AddRef(XRes *r) { return ++r->Common & 0xFFFF; }
static ULONG STDC Resource_Release(XRes *r) { DWORD c = r->Common & 0xFFFF; if (c) r->Common--; return c ? c - 1 : 0; }
static DWORD STDC Resource_GetType(XRes *r) {
    switch (r->Common & XCOMMON_TYPE_MASK) { case XCOMMON_TYPE_VB: return 6; case XCOMMON_TYPE_IB: return 7; case XCOMMON_TYPE_PALETTE: return 9;
    case XCOMMON_TYPE_SURFACE: return 1; case XCOMMON_TYPE_TEXTURE: { XPixC *p = (XPixC *)r; return XFMT_CUBEMAP(p->Format) ? 5 : XFMT_DIM(p->Format) == 3 ? 4 : 3; } }
    return 8;
}
static BOOL STDC Resource_IsBusy(XRes *r) { return FALSE; }
static void STDC Resource_Register(XRes *r, void *base) {
    DWORD d = r->Data + (DWORD)(uintptr_t)base;
    if ((r->Common & XCOMMON_TYPE_MASK) != XCOMMON_TYPE_PUSH) d &= 0x0FFFFFFF;
    r->Data = d;
}
static void STDC DestroyResource(XRes *r) {}

/* ---- render targets ---- */
static void dump_surface(IDirect3DSurface9 *src, const wchar_t *path);
static void STDC SetRenderTarget(XSurf *rt, XSurf *z) {
    if (!g_dev) return;
    if (g_log_draws) LOG("SetRenderTarget rt=%08lX(%08lX %08lX) z=%08lX", rt ? rt->Data : 0, rt ? rt->Format : 0, rt ? rt->Size : 0, z ? z->Data : 0);
    if (g_log_draws && g_cur_rt && g_cur_rt != &g_backbuf && g_cur_rt->Data != g_backbuf.Data) {   /* debug: save each off-screen pass */
        static int n; RTEntry *e = rt_find(g_cur_rt->Data);
        if (e && e->surf && n < 40) { wchar_t p[MAX_PATH]; swprintf(p, MAX_PATH, L"%s\\shots\\rt_%02d_%08lX.bmp", g_exe_dir, n++, g_cur_rt->Data); dump_surface(e->surf, p); }
    }
    EnterCriticalSection(&g_d3d_cs);
    if (rt) g_cur_rt = rt;
    g_cur_z = z;
    IDirect3DSurface9 *c = color_surface(g_cur_rt), *d = depth_surface(z);
    g_dev->SetRenderTarget(0, c);
    if (d) {
        D3DSURFACE_DESC cd, dd; c->GetDesc(&cd); d->GetDesc(&dd);
        if (dd.Width < cd.Width || dd.Height < cd.Height) d = nullptr;
    }
    g_dev->SetDepthStencilSurface(d);
    /* like D3D8, the Xbox SetRenderTarget resets the viewport to the whole new target (the character shadow
       pass draws into a 256x256 texture without setting one - keeping 640x480 pushed the silhouette off it) */
    static int vpr = -1; if (vpr < 0) vpr = ini_int(L"debug", L"rt_viewport_reset", 1);
    if (vpr) { UINT w, h; if (g_cur_rt == &g_backbuf || g_cur_rt->Data == g_backbuf.Data) { w = g_bb_w; h = g_bb_h; } else surf_dims((XPixC *)g_cur_rt, &w, &h);
      g_vp.X = 0; g_vp.Y = 0; g_vp.Width = w; g_vp.Height = h; g_vp.MinZ = 0.0f; g_vp.MaxZ = 1.0f; }
    update_viewport();
    LeaveCriticalSection(&g_d3d_cs);
}
static XSurf *STDC GetBackBuffer2(INT which) { g_backbuf.Common++; return &g_backbuf; }
static XSurf *STDC GetRenderTarget2(void) { return g_cur_rt; }
static XSurf *STDC GetDepthStencilSurface2(void) { return g_cur_z; }

/* GPU -> title memory: copy a rendered target back into its Xbox memory (honouring Xbox swizzle/format) */
static void readback_mem(IDirect3DSurface9 *src, XPixC *s) {
    EnterCriticalSection(&g_d3d_cs);
    IDirect3DSurface9 *sys = nullptr, *smallrt = nullptr;
    UINT w, h; surf_dims(s, &w, &h);
    if (SUCCEEDED(g_dev->CreateRenderTarget(w, h, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &smallrt, NULL)) &&
        SUCCEEDED(g_dev->CreateOffscreenPlainSurface(w, h, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL))) {
        if (g_in_scene) { g_dev->EndScene(); g_in_scene = 0; }
        g_dev->StretchRect(src, NULL, smallrt, NULL, D3DTEXF_LINEAR);
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(g_dev->GetRenderTargetData(smallrt, sys)) && SUCCEEDED(sys->LockRect(&lr, NULL, D3DLOCK_READONLY))) {
            TexInfo ti; xtex_info(s->Format, s->Size, &ti);
            uint8_t *dst = (uint8_t *)XBOX_PTR(mm_phys_to_virt(s->Data));
            UINT bpp = ti.bpp / 8;
            int swz = !ti.linear && !ti.compressed;
            std::vector<UINT> xo(w), yo(h);
            if (swz) { for (UINT x = 0; x < w; x++) { UINT bit = 0, o = 0; for (UINT i = 1; i < w || i < h; i <<= 1) { if (i < w) { if (x & i) o |= 1u << bit; bit++; } if (i < h) bit++; } xo[x] = o; }
                       for (UINT y = 0; y < h; y++) { UINT bit = 0, o = 0; for (UINT i = 1; i < w || i < h; i <<= 1) { if (i < w) bit++; if (i < h) { if (y & i) o |= 1u << bit; bit++; } } yo[y] = o; } }
            UINT pitch = ti.linear ? ti.pitch : w * bpp;
            {
                for (UINT y = 0; y < h; y++) for (UINT x = 0; x < w; x++) {
                    DWORD c = ((DWORD *)((uint8_t *)lr.pBits + y * lr.Pitch))[x];
                    uint8_t *o = swz ? dst + (xo[x] | yo[y]) * bpp : dst + y * pitch + x * bpp;
                    if (bpp == 4) *(DWORD *)o = (ti.fmt == 0x07 || ti.fmt == 0x1E) ? (c | 0xFF000000) : c;
                    else if (bpp == 2) *(WORD *)o = (WORD)(((c >> 8) & 0xF800) | ((c >> 5) & 0x7E0) | ((c >> 3) & 0x1F));
                    else if (bpp == 1) *o = (uint8_t)(c >> 24);
                }
            }
            sys->UnlockRect();
        }
    }
    if (sys) sys->Release(); if (smallrt) smallrt->Release();
    LeaveCriticalSection(&g_d3d_cs);
}
static void readback_rt(XSurf *s) {
    if (!g_dev || !s) return;
    
    IDirect3DSurface9 *src = nullptr;
    if (s == &g_backbuf || s->Data == g_backbuf.Data) src = g_main_rt;
    else { RTEntry *e = rt_find(s->Data); if (e && !e->is_depth) src = e->surf; }
    if (src) readback_mem(src, (XPixC *)s);
}
static void readback_if_rt(XPixC *p, UINT level) {
    if (!g_dev || level) return;
    RTEntry *e = rt_find(p->Data);
    if (e && !e->is_depth && e->surf) {
        if (e->locked) return;   /* nothing was rendered since the last lock: the memory is newer */
        readback_mem(e->surf, p);
        e->locked = 1; e->locked_hash = xtex_mem_hash(p);
        static int n; if (n++ < 10) LOG("readback of render target %08lX on lock", p->Data);
    }
}

static void swz_offsets(UINT w, UINT h, std::vector<UINT> &xo, std::vector<UINT> &yo) {
    xo.resize(w); yo.resize(h);
    for (UINT x = 0; x < w; x++) { UINT bit = 0, o = 0; for (UINT i = 1; i < w || i < h; i <<= 1) { if (i < w) { if (x & i) o |= 1u << bit; bit++; } if (i < h) bit++; } xo[x] = o; }
    for (UINT y = 0; y < h; y++) { UINT bit = 0, o = 0; for (UINT i = 1; i < w || i < h; i <<= 1) { if (i < w) bit++; if (i < h) { if (y & i) o |= 1u << bit; bit++; } } yo[y] = o; }
}
static void copy_rects_mem(XPixC *src, const RECT *srects, UINT n, XPixC *dst, const POINT *dpts) {
    TexInfo si, di; xtex_info(src->Format, src->Size, &si); xtex_info(dst->Format, dst->Size, &di);
    uint8_t *sp = (uint8_t *)XBOX_PTR(mm_phys_to_virt(src->Data)), *dp = (uint8_t *)XBOX_PTR(mm_phys_to_virt(dst->Data));
    RECT full = { 0, 0, (LONG)si.w, (LONG)si.h };
    if (!n) { n = 1; srects = &full; dpts = nullptr; }
    for (UINT r = 0; r < n; r++) {
        RECT sr = srects[r]; LONG dx = dpts ? dpts[r].x : sr.left, dy = dpts ? dpts[r].y : sr.top;
        if (si.compressed) {
            UINT bs = si.bpp == 4 ? 8 : 16, sbw = (si.w + 3) / 4, dbw = (di.w + 3) / 4;
            for (LONG by = sr.top / 4; by < (sr.bottom + 3) / 4; by++) for (LONG bx = sr.left / 4; bx < (sr.right + 3) / 4; bx++) {
                LONG ox = bx - sr.left / 4 + dx / 4, oy = by - sr.top / 4 + dy / 4;
                if (ox < 0 || oy < 0 || (UINT)ox >= dbw || (UINT)oy >= (di.h + 3) / 4) continue;
                memcpy(dp + (oy * dbw + ox) * bs, sp + (by * sbw + bx) * bs, bs);
            }
            continue;
        }
        UINT bpp = si.bpp / 8;
        std::vector<UINT> sxo, syo, dxo, dyo;
        int sswz = !si.linear, dswz = !di.linear;
        if (sswz) swz_offsets(si.w, si.h, sxo, syo);
        if (dswz) swz_offsets(di.w, di.h, dxo, dyo);
        UINT spitch = si.linear ? si.pitch : si.w * bpp, dpitch = di.linear ? di.pitch : di.w * bpp;
        for (LONG y = sr.top; y < sr.bottom; y++) for (LONG x = sr.left; x < sr.right; x++) {
            LONG ox = x - sr.left + dx, oy = y - sr.top + dy;
            if (x < 0 || y < 0 || (UINT)x >= si.w || (UINT)y >= si.h || ox < 0 || oy < 0 || (UINT)ox >= di.w || (UINT)oy >= di.h) continue;
            const uint8_t *s = sswz ? sp + (sxo[x] | syo[y]) * bpp : sp + y * spitch + x * bpp;
            uint8_t *d = dswz ? dp + (dxo[ox] | dyo[oy]) * bpp : dp + oy * dpitch + ox * bpp;
            memcpy(d, s, bpp);
        }
    }
}
static void STDC CopyRects(XSurf *src, const RECT *srects, UINT n, XSurf *dst, const POINT *dpts) {
    { static int nl; if (g_log_draws && nl++ < 20) LOG("CopyRects src=%08lX(%08lX) n=%u r0=%ld,%ld-%ld,%ld dst=%08lX(%08lX)", src->Data, src->Format, n, n ? srects[0].left : 0, n ? srects[0].top : 0, n ? srects[0].right : 0, n ? srects[0].bottom : 0, dst->Data, dst->Format); }
    if (!g_dev) return;
    EnterCriticalSection(&g_d3d_cs);
    IDirect3DSurface9 *s = nullptr;
    if (src == &g_backbuf || src->Data == g_backbuf.Data) s = g_main_rt;
    else { RTEntry *e = rt_find(src->Data); if (e && !e->is_depth) s = e->surf; }
    if (s) {
        RTEntry *de = rt_get(dst, 0);
        if (de) {
            if (!n) g_dev->StretchRect(s, NULL, de->surf, NULL, D3DTEXF_LINEAR);
            for (UINT i = 0; i < n; i++) {
                RECT sr = { (LONG)(srects[i].left * g_rscale_x), (LONG)(srects[i].top * g_rscale), (LONG)(srects[i].right * g_rscale_x), (LONG)(srects[i].bottom * g_rscale) };
                LONG dx = dpts ? dpts[i].x : srects[i].left, dy = dpts ? dpts[i].y : srects[i].top;
                RECT dr = { (LONG)(dx * g_rscale_x), (LONG)(dy * g_rscale), (LONG)(dx * g_rscale_x) + (sr.right - sr.left), (LONG)(dy * g_rscale) + (sr.bottom - sr.top) };
                g_dev->StretchRect(s, &sr, de->surf, &dr, D3DTEXF_POINT);
            }
        }
    } else {
        /* memory -> memory rect copy (title-memory surfaces) */
        copy_rects_mem((XPixC *)src, srects, n, (XPixC *)dst, dpts);
        xtex_mark_dirty(dst->Data);
    }
    LeaveCriticalSection(&g_d3d_cs);
}

/* ---- pixel shaders ---- */
static HRESULT STDC CreatePixelShader(const DWORD *def, DWORD *handle) {
    XPixelShader *p = (XPixelShader *)calloc(1, sizeof(XPixelShader));
    memcpy(p->def, def, sizeof(p->def));
    *handle = (DWORD)(uintptr_t)p;
    return 0;
}
static void STDC DeletePixelShader(DWORD h) {}
static void STDC SetPixelShader(DWORD h) {
    g_pshader = h;
    if (h) {
        XPixelShader *p = (XPixelShader *)(uintptr_t)h;
        memcpy(XD3D_RENDERSTATE, p->def, 57 * 4);
        XD3D_RENDERSTATE[XRS_PSTEXTUREMODES] = p->def[54];
    }
}
static void STDC SetPixelShaderConstant(DWORD reg, const float *data, DWORD count) {
    if (g_log_draws) LOG("   SetPixelShaderConstant reg=%lu n=%lu (%.2f %.2f %.2f %.2f) ps=%08lX", reg, count, data[0], data[1], data[2], data[3], g_pshader);
    XPixelShader *p = (XPixelShader *)(uintptr_t)g_pshader;
    for (DWORD k = 0; k < count; k++) {
        const float *f = data + k * 4;
        auto cv = [](float v) { int i = (int)(v * 255.f + 0.5f); return (DWORD)(i < 0 ? 0 : i > 255 ? 255 : i); };
        DWORD col = (cv(f[3]) << 24) | (cv(f[0]) << 16) | (cv(f[1]) << 8) | cv(f[2]);
        DWORD idx = reg + k;
        if (!p) { if (idx < 8) XD3D_RENDERSTATE[XRS_PSCONSTANT0_0 + idx] = col; continue; }
        DWORD c0m = p->def[57], c1m = p->def[58], fm = p->def[59];
        for (int st = 0; st < 8; st++) {
            if (((c0m >> (st * 4)) & 0xF) == idx) XD3D_RENDERSTATE[XRS_PSCONSTANT0_0 + st] = col;
            if (((c1m >> (st * 4)) & 0xF) == idx) XD3D_RENDERSTATE[XRS_PSCONSTANT1_0 + st] = col;
        }
        if ((fm & 0xF) == idx) XD3D_RENDERSTATE[XRS_PSFINALCOMBINERCONSTANT0] = col;
        if (((fm >> 4) & 0xF) == idx) XD3D_RENDERSTATE[XRS_PSFINALCOMBINERCONSTANT1] = col;
    }
}
DWORD d3d_current_pshader() { return g_pshader; }
XPixC *d3d_bound_texture(int s) { return g_textures[s]; }

/* ---- drawing ---- */
static void STDC DrawVerticesUP(DWORD prim, UINT count, const void *data, UINT stride) { draw_common(prim, 0, count, nullptr, 0, (const uint8_t *)data, stride); }
static void STDC DrawVertices(DWORD prim, UINT start, UINT count) { draw_common(prim, start, count, nullptr, 0, nullptr, 0); }
static void STDC DrawIndexedVertices(DWORD prim, UINT count, const WORD *idx) { draw_common(prim, 0, 0, idx, count, nullptr, 0); }
static void STDC DrawIndexedVerticesUP(DWORD prim, UINT count, const WORD *idx, const void *data, UINT stride) { draw_common(prim, 0, 0, idx, count, (const uint8_t *)data, stride); }

/* immediate mode */
static DWORD g_imm_prim; static std::vector<float> g_imm; static UINT g_imm_mask; static int g_in_begin;
static void STDC Begin(DWORD prim) { g_imm_prim = prim; g_imm.clear(); g_imm_mask = 0; g_in_begin = 1; }
static void imm_attr(int reg, float a, float b, float c, float d) {
    if (reg < 0 || reg > 15) return;
    g_vdef[reg][0] = a; g_vdef[reg][1] = b; g_vdef[reg][2] = c; g_vdef[reg][3] = d;
    if (!g_in_begin) return;
    g_imm_mask |= 1u << reg;
    if (reg == 0) { for (int r = 0; r < 16; r++) for (int k = 0; k < 4; k++) g_imm.push_back(g_vdef[r][k]); }
}
static void STDC SetVertexData2f(int reg, float a, float b) { imm_attr(reg, a, b, 0, 1); }
static void STDC SetVertexData4f(int reg, float a, float b, float c, float d) { imm_attr(reg, a, b, c, d); }
static void STDC SetVertexDataColor(int reg, DWORD col) { imm_attr(reg, ((col >> 16) & 255) / 255.f, ((col >> 8) & 255) / 255.f, (col & 255) / 255.f, (col >> 24) / 255.f); }
static void STDC End(void) {
    g_in_begin = 0;
    UINT n = (UINT)(g_imm.size() / 64);
    if (!n) return;
    /* draw via a temporary Xbox-style declaration: all used registers as FLOAT4 */
    XVShader *vs = cur_vs();
    XVShader tmp; tmp.magic = 0; tmp.vs = nullptr; tmp.stream_count = 1; tmp.reg_mask = g_imm_mask | 1;
    for (int r = 0; r < 16; r++) if ((g_imm_mask | 1) & (1u << r)) tmp.elems.push_back({ 0, r * 16, r, 0x42 });
    DWORD saved = g_vshader;
    if (vs) { tmp.program = vs->program; tmp.vs = vs->vs; }
    g_vshader = (DWORD)(uintptr_t)&tmp | 1;
    if (!vs) {
        /* fixed function with immediate data: build an FVF-less declaration path */
        tmp.program.clear();
    }
    draw_common(g_imm_prim, 0, n, nullptr, 0, (const uint8_t *)g_imm.data(), 256);
    if (vs && !vs->vs) vs->vs = tmp.vs;
    g_vshader = saved;
}

/* ---- push buffers written directly by the title ---- */
static DWORD g_push_buf[0x40000]; static DWORD g_push_const_index;
static DWORD *STDC BeginPush_4(DWORD count) {
    if (count + 1 > sizeof(g_push_buf) / 4) fatal("BeginPush count %lu too large", count);
    return g_push_buf;
}
/* inline vertex data (NV2A INLINE_ARRAY) between SET_BEGIN_END pairs, interpreted with the current
 * vertex shader declaration (D3D programmed the attribute formats from it). Attributes are packed in register order. */
static DWORD g_inl_prim; static std::vector<DWORD> g_inl; static int g_inl_active;
static void inline_flush() {
    g_inl_active = 0;
    if (g_inl.empty()) return;
    XVShader *vs = cur_vs();
    XVShader tmp; tmp.magic = 0; tmp.vs = nullptr; tmp.stream_count = 1; tmp.reg_mask = 0;
    int off = 0;
    if (vs) {
        std::vector<VElem> e = vs->elems;
        std::sort(e.begin(), e.end(), [](const VElem &a, const VElem &b) { return a.reg < b.reg; });
        for (auto &x : e) { tmp.elems.push_back({ 0, off, x.reg, x.xtype }); tmp.reg_mask |= 1u << x.reg; off += vtype_size(x.xtype); }
        tmp.program = vs->program; tmp.vs = vs->vs;
    }
    DWORD saved = g_vshader;
    UINT stride = off;
    if (vs) g_vshader = (DWORD)(uintptr_t)&tmp | 1;
    else { /* FVF: compute stride */
        DWORD fvf = g_vshader; stride = ((fvf & 0xE) == 4 ? 16 : 12) + ((fvf & 0x10) ? 12 : 0) + ((fvf & 0x40) ? 4 : 0) + ((fvf & 0x80) ? 4 : 0);
        int ntex = (fvf >> 8) & 0xF; for (int t = 0; t < ntex; t++) { int f = (fvf >> (16 + t * 2)) & 3; stride += (f == 0 ? 2 : f == 1 ? 3 : f == 2 ? 4 : 1) * 4; }
    }
    UINT n = stride ? (UINT)(g_inl.size() * 4 / stride) : 0;
    if (n) draw_common(g_inl_prim, 0, n, nullptr, 0, (const uint8_t *)g_inl.data(), stride);
    if (vs && !vs->vs) vs->vs = tmp.vs;
    g_vshader = saved;
    g_inl.clear();
}
static void push_method(DWORD method, const DWORD *data, DWORD n) {
    if (method == 0x1EA4) { g_push_const_index = data[0]; return; }          /* SET_TRANSFORM_CONSTANT_LOAD */
    if (method >= 0x0B80 && method < 0x0C00) {                                 /* SET_TRANSFORM_CONSTANT[] */
        for (DWORD i = 0; i < n; i++) { DWORD ci = g_push_const_index + i / 4; if (ci < 192) ((DWORD *)g_vsc[ci])[i & 3] = data[i]; }
        if (g_log_draws) LOG("   push consts @%lu x%lu (%.2f %.2f %.2f %.2f)", g_push_const_index, n / 4, ((float *)data)[0], ((float *)data)[1], ((float *)data)[2], ((float *)data)[3]);
        g_push_const_index += n / 4; g_vsc_dirty = 1; return;
    }
    if (method >= 0x1A00 && method < 0x1B00) {                                 /* SET_VERTEX_DATA4F_M */
        int reg = (method - 0x1A00) / 16; float *f = (float *)data; if (n >= 4) imm_attr(reg, f[0], f[1], f[2], f[3]); return;
    }
    if (method >= 0x1880 && method < 0x1900) { int reg = (method - 0x1880) / 8; float *f = (float *)data; if (n >= 2) imm_attr(reg, f[0], f[1], 0, 1); return; }
    if (method >= 0x1940 && method < 0x1980) { int reg = (method - 0x1940) / 4; SetVertexDataColor(reg, data[0]); return; }
    if (method == 0x17FC) {                                                     /* SET_BEGIN_END */
        if (data[0]) { g_inl_prim = data[0]; g_inl.clear(); g_inl_active = 1; Begin(data[0]); }
        else { if (!g_inl.empty()) { g_in_begin = 0; inline_flush(); } else End(); }
        return;
    }
    if (method == 0x1818) { g_inl.insert(g_inl.end(), data, data + n); return; } /* INLINE_ARRAY */
    static DWORD seen[64]; static int nseen;
    for (int i = 0; i < nseen; i++) if (seen[i] == method) return;
    if (nseen < 64) { seen[nseen++] = method; LOG("push: unhandled NV2A method %04lX (count %lu) first=%08lX", method, n, n ? data[0] : 0); }
}
static void STDC EndPush(DWORD *end) {
    DWORD *p = g_push_buf;
    while (p < end) {
        DWORD h = *p++;
        if (!h) continue;
        if ((h & 0xE0000003) == 0x20000000) { /* old-style jump */ break; }
        DWORD count = (h >> 18) & 0x7FF, method = h & 0x1FFC;
        int noninc = (h & 0x40000000) != 0;
        if (noninc) { for (DWORD i = 0; i < count; i++) push_method(method, p + i, 1); }
        else push_method(method, p, count);
        p += count;
    }
}

/* ---- frame ---- */
static void STDC Clear(DWORD count, const D3DRECT *rects, DWORD flags, DWORD color, float z, DWORD stencil) {
    if (!g_dev) return;
    if (g_log_draws) { LOG("Clear n=%lu flags=%lX color=%08lX z=%f pillar=%d vp=%lu,%lu %lux%lu", count, flags, color, z, g_pillar_active, g_vp.X, g_vp.Y, g_vp.Width, g_vp.Height); for (DWORD i = 0; i < count; i++) LOG("   rect %ld,%ld-%ld,%ld", rects[i].x1, rects[i].y1, rects[i].x2, rects[i].y2); }
    EnterCriticalSection(&g_d3d_cs);
    begin_scene();
    DWORD f = 0;
    if (flags & 0xF0) f |= D3DCLEAR_TARGET;
    if (flags & 1) f |= D3DCLEAR_ZBUFFER;
    if (flags & 2) f |= D3DCLEAR_STENCIL;
    IDirect3DSurface9 *ds = nullptr; g_dev->GetDepthStencilSurface(&ds);
    if (!ds) f &= ~(D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL); else ds->Release();
    /* 4:3 fill: the title masks 4:3 screens by clearing the two side bars (0..x0, W-x0..W, full height) on the back
     * buffer; the stretched picture covers them, so drop that mask */
    if (g_widescreen && g_cfg.stretch43 && count == 2 && g_cur_rt && (g_cur_rt == &g_backbuf || g_cur_rt->Data == g_backbuf.Data)) {
        const D3DRECT &a = rects[0], &b = rects[1];
        LONG W = (LONG)g_bb_w, H = (LONG)g_bb_h, x0 = a.x2;
        if (a.x1 == 0 && a.y1 == 0 && a.y2 == H && x0 > 0 && x0 * 8 < W * 2 && b.x1 == W - x0 && b.x2 == W && b.y1 == 0 && b.y2 == H) {
            LeaveCriticalSection(&g_d3d_cs); return;
        }
    }
    std::vector<D3DRECT> r; r.reserve(count);
    for (DWORD i = 0; i < count; i++) {
        /* 4:3 fill: the title's rects follow the stretch - its clear of the 4:3 area becomes full width and its
         * black side-bar clears end up off screen (they used to paint the bars back over the stretched picture) */
        float x1 = (rects[i].x1 - g_pb_x0) * g_pb_k, x2 = (rects[i].x2 - g_pb_x0) * g_pb_k;
        if (g_pillar_active) { if (x1 < 0) x1 = 0; if (x2 > (float)g_bb_w) x2 = (float)g_bb_w; if (x2 <= x1) continue; }
        r.push_back({ (LONG)(x1 * g_rscale_x), (LONG)(rects[i].y1 * g_rscale), (LONG)(x2 * g_rscale_x), (LONG)(rects[i].y2 * g_rscale) });
    }
    if (count && r.empty()) f = 0;
    count = (DWORD)r.size();
    /* clear ignores the viewport on Xbox: use the whole target */
    D3DVIEWPORT9 old; g_dev->GetViewport(&old);
    IDirect3DSurface9 *rt = nullptr; g_dev->GetRenderTarget(0, &rt);
    if (rt) { D3DSURFACE_DESC d; rt->GetDesc(&d); D3DVIEWPORT9 full = { 0, 0, d.Width, d.Height, 0, 1 }; g_dev->SetViewport(&full); rt->Release(); }
    if (f) g_dev->Clear(count, count ? r.data() : nullptr, f, color, z, stencil);
    g_dev->SetViewport(&old);
    LeaveCriticalSection(&g_d3d_cs);
}

static LARGE_INTEGER g_last_present, g_qpf;
/* save the internal frame (scaled to 640x480) as a BMP: F12, or every N frames via [debug] dump_every=N */
static void dump_surface(IDirect3DSurface9 *src, const wchar_t *path) {   /* debug: save any render target (with alpha as a second image) */
    D3DSURFACE_DESC d; src->GetDesc(&d); IDirect3DSurface9 *sys = nullptr;
    if (FAILED(g_dev->CreateOffscreenPlainSurface(d.Width, d.Height, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL))) return;
    D3DLOCKED_RECT lr;
    if (SUCCEEDED(g_dev->GetRenderTargetData(src, sys)) && SUCCEEDED(sys->LockRect(&lr, NULL, D3DLOCK_READONLY))) {
        FILE *f = _wfopen(path, L"wb");
        if (f) {
            DWORD w = d.Width * 2, h = d.Height, sz = w * h * 3 + 54; uint8_t hdr[54] = { 'B', 'M' };
            *(DWORD *)(hdr + 2) = sz; *(DWORD *)(hdr + 10) = 54; *(DWORD *)(hdr + 14) = 40; *(LONG *)(hdr + 18) = w; *(LONG *)(hdr + 22) = h;
            *(WORD *)(hdr + 26) = 1; *(WORD *)(hdr + 28) = 24; fwrite(hdr, 1, 54, f);
            std::vector<uint8_t> row((w * 3 + 3) & ~3u);
            for (int y = h - 1; y >= 0; y--) { DWORD *q = (DWORD *)((uint8_t *)lr.pBits + y * lr.Pitch);
                for (DWORD x = 0; x < d.Width; x++) { row[x * 3] = q[x] & 255; row[x * 3 + 1] = (q[x] >> 8) & 255; row[x * 3 + 2] = (q[x] >> 16) & 255;
                    uint8_t a = q[x] >> 24; row[(d.Width + x) * 3] = row[(d.Width + x) * 3 + 1] = row[(d.Width + x) * 3 + 2] = a; }
                fwrite(row.data(), 1, row.size(), f); }
            fclose(f);
        }
        sys->UnlockRect();
    }
    sys->Release();
}
static void dump_frame(const wchar_t *path) {
    IDirect3DSurface9 *smallrt = nullptr, *sys = nullptr;
    /* saved as displayed: 16:9 in widescreen (the frame is anamorphic) */
    UINT ow = g_widescreen ? (g_bb_h * 16 / 9) & ~3u : g_bb_w, oh = g_bb_h;
    if (SUCCEEDED(g_dev->CreateRenderTarget(ow, oh, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &smallrt, NULL)) &&
        SUCCEEDED(g_dev->CreateOffscreenPlainSurface(ow, oh, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL))) {
        D3DSURFACE_DESC md; g_main_rt->GetDesc(&md);
        RECT sr = { 0, 0, (LONG)md.Width, (LONG)md.Height };
        g_dev->StretchRect(g_main_rt, &sr, smallrt, NULL, D3DTEXF_LINEAR);
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(g_dev->GetRenderTargetData(smallrt, sys)) && SUCCEEDED(sys->LockRect(&lr, NULL, D3DLOCK_READONLY))) {
            FILE *f = _wfopen(path, L"wb");
            if (f) {
                DWORD w = ow, h = oh, sz = w * h * 3 + 54; uint8_t hdr[54] = { 'B', 'M' };
                *(DWORD *)(hdr + 2) = sz; *(DWORD *)(hdr + 10) = 54; *(DWORD *)(hdr + 14) = 40; *(LONG *)(hdr + 18) = w; *(LONG *)(hdr + 22) = h;
                *(WORD *)(hdr + 26) = 1; *(WORD *)(hdr + 28) = 24; fwrite(hdr, 1, 54, f);
                std::vector<uint8_t> row(w * 3);
                for (int y = h - 1; y >= 0; y--) { DWORD *p = (DWORD *)((uint8_t *)lr.pBits + y * lr.Pitch);
                    for (DWORD x = 0; x < w; x++) { row[x * 3] = p[x] & 255; row[x * 3 + 1] = (p[x] >> 8) & 255; row[x * 3 + 2] = (p[x] >> 16) & 255; }
                    fwrite(row.data(), 1, w * 3, f); }
                fclose(f);
            }
            sys->UnlockRect();
        }
    }
    if (sys) sys->Release(); if (smallrt) smallrt->Release();
}
/* ---------------- render targets at the current internal scale ---------------- */
static void release_targets() {
    if (g_main_rt) { g_main_rt->Release(); g_main_rt = nullptr; }
    if (g_main_rt_tex) { g_main_rt_tex->Release(); g_main_rt_tex = nullptr; }
    if (g_main_z) { g_main_z->Release(); g_main_z = nullptr; }
    for (int i = 0; i < 2; i++) { if (g_post_surf[i]) g_post_surf[i]->Release(); if (g_post_tex[i]) g_post_tex[i]->Release(); g_post_surf[i] = nullptr; g_post_tex[i] = nullptr; }
    for (auto &r : g_rts) { if (r.surf) r.surf->Release(); if (r.tex) r.tex->Release(); }
    g_rts.clear();
}
static bool create_targets() {
    UINT iw = (UINT)(g_bb_w * g_rscale_x), ih = (UINT)(g_bb_h * g_rscale);
    if (FAILED(g_dev->CreateTexture(iw, ih, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_main_rt_tex, NULL))) return false;
    g_main_rt_tex->GetSurfaceLevel(0, &g_main_rt);
    if (FAILED(g_dev->CreateDepthStencilSurface(iw, ih, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &g_main_z, NULL))) return false;
    for (int i = 0; i < 2; i++)
        if (SUCCEEDED(g_dev->CreateTexture(iw, ih, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_post_tex[i], NULL))) g_post_tex[i]->GetSurfaceLevel(0, &g_post_surf[i]);
    return true;
}
static void apply_scale_change() {
    LONG want = g_cfg.scale;
    if ((float)want == g_rscale) return;
    float old = g_rscale;
    release_targets();
    set_rscale((float)want);
    if (!create_targets()) {
        LOG("render scale %ldx failed (out of video memory?) - back to %.0fx", want, old);
        release_targets(); set_rscale(old); g_cfg.scale = (LONG)old; create_targets();
    } else LOG("internal resolution now %.0fx (%ux%u)", g_rscale, (UINT)(g_bb_w * g_rscale_x), (UINT)(g_bb_h * g_rscale));
}

/* ---------------- final composite: post effects at internal resolution, then upscale to the window ---------------- */
static const char *VS_BLIT = R"(
float4 hp : register(c0);
struct V { float4 p : POSITION; float2 t : TEXCOORD0; };
V main(float4 p : POSITION, float2 t : TEXCOORD0) { V o; o.p = float4(p.xy + hp.xy, 0, 1); o.t = t; return o; }
)";
static const char *PS_COPY = R"(
sampler2D s : register(s0);
float4 main(float2 t : TEXCOORD0) : COLOR { return float4(tex2D(s, t).rgb, 1); }
)";
/* Catmull-Rom bicubic in 9 bilinear taps */
static const char *PS_BICUBIC = R"(
sampler2D s : register(s0);
float4 ts : register(c1);   // w, h, 1/w, 1/h of the source
float4 main(float2 uv : TEXCOORD0) : COLOR {
    float2 sp = uv * ts.xy, t1 = floor(sp - 0.5) + 0.5, f = sp - t1;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2, o12 = w2 / w12;
    float2 p0 = (t1 - 1) * ts.zw, p3 = (t1 + 2) * ts.zw, p12 = (t1 + o12) * ts.zw;
    float3 r = 0;
    r += tex2D(s, float2(p0.x,  p0.y)).rgb  * w0.x  * w0.y;  r += tex2D(s, float2(p12.x, p0.y)).rgb  * w12.x * w0.y;  r += tex2D(s, float2(p3.x,  p0.y)).rgb  * w3.x  * w0.y;
    r += tex2D(s, float2(p0.x,  p12.y)).rgb * w0.x  * w12.y; r += tex2D(s, float2(p12.x, p12.y)).rgb * w12.x * w12.y; r += tex2D(s, float2(p3.x,  p12.y)).rgb * w3.x  * w12.y;
    r += tex2D(s, float2(p0.x,  p3.y)).rgb  * w0.x  * w3.y;  r += tex2D(s, float2(p12.x, p3.y)).rgb  * w12.x * w3.y;  r += tex2D(s, float2(p3.x,  p3.y)).rgb  * w3.x  * w3.y;
    return float4(saturate(r), 1);
}
)";
static const char *PS_FXAA = R"(
sampler2D s : register(s0);
float4 ts : register(c1);
float4 main(float2 uv : TEXCOORD0) : COLOR {
    float2 rcp = ts.zw;
    float3 nw = tex2D(s, uv + float2(-1, -1) * rcp).rgb, ne = tex2D(s, uv + float2(1, -1) * rcp).rgb;
    float3 sw = tex2D(s, uv + float2(-1, 1) * rcp).rgb, se = tex2D(s, uv + float2(1, 1) * rcp).rgb, m = tex2D(s, uv).rgb;
    float3 L = float3(0.299, 0.587, 0.114);
    float lnw = dot(nw, L), lne = dot(ne, L), lsw = dot(sw, L), lse = dot(se, L), lm = dot(m, L);
    float lmin = min(lm, min(min(lnw, lne), min(lsw, lse))), lmax = max(lm, max(max(lnw, lne), max(lsw, lse)));
    float2 dir = float2(-((lnw + lne) - (lsw + lse)), (lnw + lsw) - (lne + lse));
    float red = max((lnw + lne + lsw + lse) * (0.25 / 8.0), 1.0 / 128.0);
    float rmin = 1.0 / (min(abs(dir.x), abs(dir.y)) + red);
    dir = clamp(dir * rmin, -8.0, 8.0) * rcp;
    float3 a = 0.5 * (tex2D(s, uv + dir * (1.0 / 3.0 - 0.5)).rgb + tex2D(s, uv + dir * (2.0 / 3.0 - 0.5)).rgb);
    float3 b = a * 0.5 + 0.25 * (tex2D(s, uv - dir * 0.5).rgb + tex2D(s, uv + dir * 0.5).rgb);
    float lb = dot(b, L);
    return float4((lb < lmin || lb > lmax) ? a : b, 1);
}
)";
/* contrast-adaptive sharpening (own implementation of the well-known CAS idea) */
static const char *PS_SHARPEN = R"(
sampler2D s : register(s0);
float4 ts : register(c1);
float4 k : register(c2);    // x = sharpness 0..1
float4 main(float2 uv : TEXCOORD0) : COLOR {
    float2 d = ts.zw;
    float3 c = tex2D(s, uv).rgb, n = tex2D(s, uv + float2(0, -d.y)).rgb, so = tex2D(s, uv + float2(0, d.y)).rgb;
    float3 e = tex2D(s, uv + float2(d.x, 0)).rgb, w = tex2D(s, uv + float2(-d.x, 0)).rgb;
    float3 mn = min(c, min(min(n, so), min(e, w))), mx = max(c, max(max(n, so), max(e, w)));
    float3 amp = sqrt(saturate(min(mn, 2.0 - mx) / max(mx, 1e-5)));
    float3 wt = -amp / lerp(8.0, 5.0, k.x);
    return float4(saturate((c + (n + so + e + w) * wt) / (1.0 + 4.0 * wt)), 1);
}
)";
static IDirect3DVertexShader9 *g_vs_blit; static IDirect3DPixelShader9 *g_ps_copy, *g_ps_bicubic, *g_ps_fxaa, *g_ps_sharpen;
static IDirect3DVertexDeclaration9 *g_blit_decl;
static IDirect3DStateBlock9 *g_sb;

static IDirect3DPixelShader9 *mk_ps(const char *src) {
    void *bc = hlsl_compile(src, "ps_3_0", "post"); IDirect3DPixelShader9 *ps = nullptr;
    if (bc) { g_dev->CreatePixelShader((const DWORD *)bc, &ps); free(bc); }
    return ps;
}
static void blit_init() {
    if (g_vs_blit) return;
    void *bc = hlsl_compile(VS_BLIT, "vs_3_0", "blitvs");
    if (bc) { g_dev->CreateVertexShader((const DWORD *)bc, &g_vs_blit); free(bc); }
    g_ps_copy = mk_ps(PS_COPY); g_ps_bicubic = mk_ps(PS_BICUBIC); g_ps_fxaa = mk_ps(PS_FXAA); g_ps_sharpen = mk_ps(PS_SHARPEN);
    D3DVERTEXELEMENT9 el[] = { { 0, 0, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_POSITION, 0 }, { 0, 8, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0 }, D3DDECL_END() };
    g_dev->CreateVertexDeclaration(el, &g_blit_decl);
}
/* draw src texture into the current target's viewport rect with the given pixel shader */
static void blit(IDirect3DTexture9 *src, UINT sw, UINT sh, IDirect3DPixelShader9 *ps, const D3DVIEWPORT9 &vp, int linear) {
    g_dev->SetViewport(&vp);
    float hp[4] = { -1.0f / vp.Width, 1.0f / vp.Height, 0, 0 };
    float ts[4] = { (float)sw, (float)sh, 1.0f / sw, 1.0f / sh };
    g_dev->SetVertexShaderConstantF(0, hp, 1);
    g_dev->SetPixelShaderConstantF(1, ts, 1);
    g_dev->SetPixelShader(ps);
    g_dev->SetTexture(0, src);
    g_dev->SetSamplerState(0, D3DSAMP_MINFILTER, linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
    g_dev->SetSamplerState(0, D3DSAMP_MAGFILTER, linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
    float u0 = g_blit_u0, u1 = g_blit_u1;
    float q[4][4] = { { -1, 1, u0, 0 }, { 1, 1, u1, 0 }, { -1, -1, u0, 1 }, { 1, -1, u1, 1 } };
    g_dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, 16);
}
static void composite_to_backbuffer(IDirect3DSurface9 *bb, UINT cw, UINT ch) {
    blit_init();
    if (!g_vs_blit || !g_ps_copy) { RECT r = { 0, 0, (LONG)cw, (LONG)ch }; g_dev->StretchRect(g_main_rt, NULL, bb, &r, D3DTEXF_LINEAR); return; }
    if (!g_sb) g_dev->CreateStateBlock(D3DSBT_ALL, &g_sb);
    if (g_sb) g_sb->Capture();
    g_dev->BeginScene();
    g_dev->SetVertexShader(g_vs_blit); g_dev->SetVertexDeclaration(g_blit_decl);
    g_dev->SetRenderState(D3DRS_ZENABLE, FALSE); g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE); g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    g_dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE); g_dev->SetRenderState(D3DRS_STENCILENABLE, FALSE); g_dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    g_dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF); g_dev->SetRenderState(D3DRS_FOGENABLE, FALSE); g_dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    g_dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); g_dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    g_dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE); g_dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
    g_dev->SetDepthStencilSurface(nullptr);
    UINT iw = (UINT)(g_bb_w * g_rscale_x), ih = (UINT)(g_bb_h * g_rscale);
    D3DVIEWPORT9 full = { 0, 0, iw, ih, 0, 1 };
    IDirect3DTexture9 *src = g_main_rt_tex; int ping = 0;
    if (g_cfg.fxaa && g_ps_fxaa && g_post_surf[ping]) {
        g_dev->SetRenderTarget(0, g_post_surf[ping]); blit(src, iw, ih, g_ps_fxaa, full, 1); src = g_post_tex[ping]; ping ^= 1;
    }
    if (g_cfg.sharpen && g_ps_sharpen && g_post_surf[ping]) {
        float k[4] = { g_cfg.sharpen == 1 ? 0.3f : g_cfg.sharpen == 2 ? 0.6f : 1.0f, 0, 0, 0 };
        g_dev->SetPixelShaderConstantF(2, k, 1);
        g_dev->SetRenderTarget(0, g_post_surf[ping]); blit(src, iw, ih, g_ps_sharpen, full, 0); src = g_post_tex[ping]; ping ^= 1;
    }
    /* destination rectangle */
    UINT dx = 0, dy = 0, dw = cw, dh = ch;
    UINT aw = g_widescreen ? 16 : 4, ah = g_widescreen ? 9 : 3;   /* picture aspect: the game's widescreen mode is 16:9 */
    if (g_cfg.aspect == 0) {
        if (cw * ah > ch * aw) { dw = ch * aw / ah; dx = (cw - dw) / 2; } else { dh = cw * ah / aw; dy = (ch - dh) / 2; }
    } else if (g_cfg.aspect == 2) {
        UINT bw = g_widescreen ? g_bb_w * 4 / 3 : g_bb_w;
        UINT k = cw / bw < ch / g_bb_h ? cw / bw : ch / g_bb_h; if (k < 1) k = 1;
        dw = bw * k; dh = g_bb_h * k; if (dw > cw) dw = cw; if (dh > ch) dh = ch; dx = (cw - dw) / 2; dy = (ch - dh) / 2;
    }
    g_dev->SetRenderTarget(0, bb);
    D3DRECT all = { 0, 0, (LONG)cw, (LONG)ch };
    g_dev->Clear(1, &all, D3DCLEAR_TARGET, 0, 1, 0);
    D3DVIEWPORT9 dv = { dx, dy, dw ? dw : 1, dh ? dh : 1, 0, 1 };
    if (g_cfg.filter == 2 && g_ps_bicubic && (dw != iw || dh != ih)) blit(src, iw, ih, g_ps_bicubic, dv, 1);
    else blit(src, iw, ih, g_ps_copy, dv, g_cfg.filter != 0);
    g_dev->EndScene();
    if (g_sb) g_sb->Apply();
    g_rs_valid = 0; g_tss_valid = 0;
}

static LARGE_INTEGER g_work_start; static double g_work_acc; static UINT g_work_n;
extern "C" void fpu_probe(const char *where);
static DWORD STDC Swap(DWORD flags) {
    fpu_probe("Swap");
    if (!g_dev) return 0;
    { LARGE_INTEGER t; QueryPerformanceCounter(&t); if (g_work_start.QuadPart && g_qpf.QuadPart) { g_work_acc += (double)(t.QuadPart - g_work_start.QuadPart) * 1000.0 / g_qpf.QuadPart; g_work_n++; } }
    EnterCriticalSection(&g_d3d_cs);
    if (g_in_scene) { g_dev->EndScene(); g_in_scene = 0; }
    /* upscale the internal target into the window-sized part of the back buffer */
    RECT cr; GetClientRect(g_hwnd, &cr);
    UINT cw = cr.right > 0 ? cr.right : 1, ch = cr.bottom > 0 ? cr.bottom : 1;
    if (cw > g_bbuf_w) cw = g_bbuf_w; if (ch > g_bbuf_h) ch = g_bbuf_h;
    IDirect3DSurface9 *bb = nullptr;
    if (SUCCEEDED(g_dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) { composite_to_backbuffer(bb, cw, ch); bb->Release(); }
    {
        static UINT fno; static int every = -1; fno++;
        if (every < 0) { wchar_t ini[MAX_PATH]; swprintf(ini, MAX_PATH, L"%s\\" GAME_INI, g_exe_dir); every = GetPrivateProfileIntW(L"debug", L"dump_every", 0, ini); }
        static int f12_prev; int f12 = (GetAsyncKeyState(VK_F12) & 0x8000) != 0;
        static int dfrom = -1; if (dfrom < 0) dfrom = ini_int(L"debug", L"dump_from", 0);
        if ((every && fno % every == 0 && fno >= (UINT)dfrom) || (f12 && !f12_prev) || InterlockedExchange(&g_shot_request, 0)) {
            wchar_t p[MAX_PATH]; swprintf(p, MAX_PATH, L"%s\\shots", g_exe_dir); CreateDirectoryW(p, NULL);
            swprintf(p, MAX_PATH, L"%s\\shots\\frame_%05u.bmp", g_exe_dir, fno); dump_frame(p);
        }
        f12_prev = f12;
    }
    RECT src = { 0, 0, (LONG)cw, (LONG)ch };
    HRESULT hr = g_dev->Present(&src, NULL, NULL, NULL);
    apply_scale_change();
    if (hr == D3DERR_DEVICELOST) LOG("device lost");
    g_dev->SetRenderTarget(0, color_surface(g_cur_rt));
    g_dev->SetDepthStencilSurface(depth_surface(g_cur_z));
    update_viewport();
    xtex_frame();
    LeaveCriticalSection(&g_d3d_cs);
    /* frame pacing on the 60 Hz vblank counter, like the Xbox flip: wait until `interval` vblanks have
     * passed since the previous swap; the next vblank callback then reports D3DVBLANK_SWAPDONE. */
    {
#ifdef DEMOS_RUNTIME
        DWORD interval = g_presentation_interval >= 2 ? 2 : 1;   /* the frame rate option is for the game */
#else
        DWORD interval = g_presentation_interval >= 2 && !g_cfg.fps60 ? 2 : 1;
#endif
        static DWORD last_vb;
        while ((LONG)(g_vblank_count - (last_vb + interval)) < 0) Sleep(1);
        DWORD now_vb = g_vblank_count, took = now_vb - last_vb;
        last_vb = now_vb;
        g_swap_done_pending = 1;
        frame_rate_advance(took);
    }
    {   /* fps for the title bar */
        static LARGE_INTEGER t0; static UINT n; LARGE_INTEGER t; QueryPerformanceCounter(&t); n++;
        if (!t0.QuadPart) t0 = t;
        double el = (double)(t.QuadPart - t0.QuadPart) / g_qpf.QuadPart;
        if (el >= 0.5) { if (g_cfg.show_fps) window_set_title_fps((float)(n / el)); n = 0; t0 = t; }
    }
    static UINT frames; if (++frames % 300 == 1) { LOG("frame %u draws=%u work=%.2f ms/frame", frames, g_draws_frame, g_work_n ? g_work_acc / g_work_n : 0.0); g_work_acc = 0; g_work_n = 0; }
    static int log_frame = -1; if (log_frame < 0) log_frame = ini_int(L"debug", L"log_frame", 0);
    g_log_draws = (frames == (UINT)log_frame);
    if (0) {
        static const uint8_t sig[8] = { 0x9e, 0x69, 0x53, 0x3f, 0x36, 0x88, 0xe5, 0x48 };
        for (uint32_t a = 0x80600000; a < 0x88000000;) {
            MEMORY_BASIC_INFORMATION mb; VirtualQuery((void *)(uintptr_t)a, &mb, sizeof(mb));
            uint32_t end = (uint32_t)(uintptr_t)mb.BaseAddress + (uint32_t)mb.RegionSize;
            if (mb.State == MEM_COMMIT) for (uint32_t p = a; p + 8 <= end; p += 4) if (!memcmp((void *)(uintptr_t)p, sig, 8)) LOG("font signature found at %08X", p - 4);
            a = end;
        }
        LOG("---- draw log ----"); for (int i = 0; i < 4; i++) LOG(" c[%d]=%.3f %.3f %.3f %.3f", 58 + i % 2, g_vsc[58 + i % 2][0], g_vsc[58 + i % 2][1], g_vsc[58 + i % 2][2], g_vsc[58 + i % 2][3]); }
    g_draws_frame = 0;
    QueryPerformanceCounter(&g_work_start);
    return ++g_swap_count;
}

static DWORD WINAPI vblank_thread(void *) {
    LARGE_INTEGER f, t0, t; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    for (;;) {
        g_vblank_count++;
        DWORD flags = InterlockedExchange((volatile LONG *)&g_swap_done_pending, 0) ? 1 /* D3DVBLANK_SWAPDONE */ : 0;
        if (g_vblank_cb) { DWORD data[3] = { g_vblank_count, g_swap_count, flags }; g_vblank_cb(data); }
        LONGLONG next = t0.QuadPart + (LONGLONG)(g_vblank_count + 1) * f.QuadPart / 60;
        QueryPerformanceCounter(&t);
        LONGLONG ms = (next - t.QuadPart) * 1000 / f.QuadPart;
        if (ms > 0) Sleep((DWORD)ms);
    }
}
static void STDC SetVerticalBlankCallback(void *cb) { g_vblank_cb = (void (__cdecl *)(void *))cb; LOG("SetVerticalBlankCallback(%p)", cb); }
/* D3DFIELD_STATUS: field (3 = progressive), vertical blanks so far */
static void STDC GetDisplayFieldStatus(DWORD *s) { s[0] = 3; s[1] = g_vblank_count; }
/* D3DDISPLAYMODE: width, height, refresh rate, flags, format (X8R8G8B8 linear) */
static void STDC GetDisplayMode(DWORD *m) { m[0] = g_bb_w; m[1] = g_bb_h; m[2] = 60; m[3] = 0; m[4] = 0x1E; }
static HRESULT STDC PersistDisplay(void) { return S_OK; }   /* keeps the last picture up while another program starts */
static void *STDC AllocContiguousMemory(DWORD size, DWORD attr) { return mm_alloc_contiguous(size, 0x1000); }
static void STDC BlockUntilVerticalBlank(void) { DWORD v = g_vblank_count; while (g_vblank_count == v) Sleep(1); }
static DWORD STDC InsertFence(void) { return ++g_fence; }
static void STDC BlockOnFence(DWORD f) {}
static BOOL STDC IsBusy(void) { return FALSE; }
static void STDC SetFlickerFilter(DWORD f) {}
static void STDC SetSoftDisplayFilter(BOOL e) {}
static void STDC SetGammaRamp(DWORD f, const void *ramp) {}
static ULONG STDC Device_Release(void) { return 1; }
static void STDC KickOff(void) {}
static void STDC Nop1(DWORD a) {}
static void STDC Nop2(DWORD a, DWORD b) {}
static DWORD STDC SetFence(DWORD f) { return ++g_fence; }

/* ---- XDK default device state (the original CreateDevice seeds these) ---- */
static void seed_default_states(int autodepth) {
    DWORD *rs = XD3D_RENDERSTATE; float one = 1.0f, sixtyfour = 64.0f; DWORD f1 = *(DWORD *)&one, f64 = *(DWORD *)&sixtyfour;
    for (int i = XRS_ZFUNC; i < XRS_MAX; i++) rs[i] = 0;
    rs[XRS_ZFUNC] = 0x203; rs[XRS_ALPHAFUNC] = 0x207; rs[XRS_SRCBLEND] = 1; rs[XRS_DESTBLEND] = 0; rs[XRS_ZWRITEENABLE] = 1;
    rs[XRS_SHADEMODE] = 0x1D01; rs[XRS_COLORWRITEENABLE] = 0x01010101; rs[XRS_STENCILZFAIL] = 0x1E00; rs[XRS_STENCILPASS] = 0x1E00;
    rs[XRS_STENCILFUNC] = 0x207; rs[XRS_STENCILMASK] = 0xFFFFFFFF; rs[XRS_STENCILWRITEMASK] = 0xFFFFFFFF; rs[XRS_BLENDOP] = 0x8006;
    rs[XRS_FOGEND] = f1; rs[XRS_FOGDENSITY] = f1; rs[XRS_LIGHTING] = 1; rs[XRS_COLORVERTEX] = 1; rs[XRS_LOCALVIEWER] = 1;
    rs[XRS_DIFFUSEMATERIALSOURCE] = 1; rs[XRS_SPECULARMATERIALSOURCE] = 2; rs[XRS_BACKDIFFUSEMATERIALSOURCE] = 1; rs[XRS_BACKSPECULARMATERIALSOURCE] = 2;
    rs[XRS_POINTSIZE] = f1; rs[XRS_POINTSCALE_A] = f1; rs[XRS_POINTSIZE_MAX] = f64; rs[XRS_FILLMODE] = 0x1B02; rs[XRS_BACKFILLMODE] = 0x1B02;
    rs[XRS_ZENABLE] = autodepth ? 1 : 0; rs[XRS_STENCILFAIL] = 0x1E00; rs[XRS_FRONTFACE] = 0x900; rs[XRS_CULLMODE] = 0x901;
    rs[XRS_TEXTUREFACTOR] = 0xFFFFFFFF; rs[XRS_MULTISAMPLEMASK] = 0xFFFFFFFF; rs[XRS_LINEWIDTH] = f1; rs[XRS_MULTISAMPLEANTIALIAS] = 1;
    for (int st = 0; st < 4; st++) {
        DWORD *t = XD3D_TEXTURESTATE + st * 32; memset(t, 0, 32 * 4);
        t[XTSS_ADDRESSU] = t[XTSS_ADDRESSV] = t[XTSS_ADDRESSW] = 1; t[XTSS_MAGFILTER] = t[XTSS_MINFILTER] = 1; t[XTSS_MAXANISOTROPY] = 1;
        t[XTSS_COLOROP] = st == 0 ? 4 : 1; t[XTSS_ALPHAOP] = st == 0 ? 2 : 1; t[XTSS_COLORARG1] = t[XTSS_ALPHAARG1] = 2;
        t[XTSS_COLORARG2] = t[XTSS_ALPHAARG2] = 1; t[XTSS_COLORARG0] = t[XTSS_ALPHAARG0] = 1; t[XTSS_RESULTARG] = 1; t[XTSS_TEXCOORDINDEX] = st;
    }
    g_rs_valid = 0; g_tss_valid = 0;
}

/* ---- device creation ---- */
static HRESULT STDC Direct3D_CreateDevice(UINT adapter, DWORD type, HWND hwnd, DWORD flags, DWORD *pp, void **out) {
    InitializeCriticalSection(&g_d3d_cs);
    QueryPerformanceFrequency(&g_qpf); QueryPerformanceCounter(&g_last_present);
    g_bb_w = pp[0] ? pp[0] : 640; g_bb_h = pp[1] ? pp[1] : 480;
    g_presentation_interval = pp[12];
    LOG("Direct3D_CreateDevice: %ux%u fmt=%lX count=%lu ms=%lX swap=%lu autodepth=%lu dfmt=%lX flags=%lX interval=%lX",
        pp[0], pp[1], pp[2], pp[3], pp[4], pp[5], pp[8], pp[9], pp[10], pp[12]);
    g_widescreen = (pp[10] & 0x10) != 0;     /* D3DPRESENTFLAG_WIDESCREEN: anamorphic 16:9 frame */
    set_rscale((float)g_cfg.scale);
    g_d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!g_d3d) fatal("Direct3DCreate9 failed");
    D3DPRESENT_PARAMETERS d = {};
    /* back buffer as large as the desktop: any window/fullscreen size is presented 1:1 from a sub-rectangle */
    g_bbuf_w = GetSystemMetrics(SM_CXVIRTUALSCREEN); g_bbuf_h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (g_bbuf_w < 1280) g_bbuf_w = 1280; if (g_bbuf_h < 960) g_bbuf_h = 960; if (g_bbuf_w > 7680) g_bbuf_w = 7680; if (g_bbuf_h > 4320) g_bbuf_h = 4320;
    d.BackBufferWidth = g_bbuf_w; d.BackBufferHeight = g_bbuf_h;
    d.BackBufferFormat = D3DFMT_X8R8G8B8; d.BackBufferCount = 1; d.SwapEffect = D3DSWAPEFFECT_DISCARD;
    d.hDeviceWindow = g_hwnd; d.Windowed = TRUE; d.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    /* "device lost" here means the display is not available for a moment (another program is just leaving or entering
     * full screen, the screen is locked): wait for it */
    HRESULT hr;
    for (int tries = 0; ; tries++) {
        hr = g_d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, g_hwnd,
            D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED | D3DCREATE_FPU_PRESERVE, &d, &g_dev);
        if (hr != D3DERR_DEVICELOST || tries >= 60) { if (tries) LOG("CreateDevice: display ready after %d tries, hr=%08lX", tries + 1, (unsigned long)hr); break; }
        Sleep(250);
    }
    if (FAILED(hr)) fatal("IDirect3D9::CreateDevice failed %08lX", hr);
    UINT iw = (UINT)(g_bb_w * g_rscale_x), ih = (UINT)(g_bb_h * g_rscale);
    if (!create_targets()) fatal("could not create %ux%u render targets", iw, ih);
    g_dev->CreateVertexBuffer(DVB_SIZE, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &g_dvb, NULL);
    g_dev->CreateIndexBuffer(DIB_SIZE, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &g_dib, NULL);
    /* Xbox-side surfaces for back buffer and auto depth */
    auto lg = [](UINT v) { UINT l = 0; while ((1u << l) < v) l++; return l; };
    UINT pitch = g_bb_w * 4;
    g_backbuf.Common = 1 | XCOMMON_TYPE_SURFACE | XCOMMON_D3DCREATED;
    g_backbuf.Format = 1 | (2 << 4) | (0x12 << 8) | (1 << 16);   /* LIN_A8R8G8B8 */
    g_backbuf.Size = (g_bb_w - 1) | ((g_bb_h - 1) << 12) | (((pitch + 63) / 64 - 1) << 24);
    g_backbuf.Data = mm_virt_to_phys((uint32_t)(uintptr_t)mm_alloc_contiguous(pitch * g_bb_h, 0x1000));
    g_frontbuf = g_backbuf;
    g_autodepth.Common = 1 | XCOMMON_TYPE_SURFACE | XCOMMON_D3DCREATED;
    g_autodepth.Format = 1 | (2 << 4) | (0x2E << 8) | (1 << 16);  /* LIN_D24S8 */
    g_autodepth.Size = g_backbuf.Size;
    g_autodepth.Data = mm_virt_to_phys((uint32_t)(uintptr_t)mm_alloc_contiguous(pitch * g_bb_h, 0x1000));
    (void)lg;
    g_cur_rt = &g_backbuf; g_cur_z = pp[8] ? &g_autodepth : nullptr;
    seed_default_states(pp[8] != 0);
    g_dev->SetRenderTarget(0, g_main_rt); g_dev->SetDepthStencilSurface(g_cur_z ? g_main_z : nullptr);
    g_vp = { 0, 0, g_bb_w, g_bb_h, 0, 1 }; update_viewport();
    for (int i = 0; i < 10; i++) { memset(&g_xforms[i], 0, sizeof(D3DMATRIX)); g_xforms[i]._11 = g_xforms[i]._22 = g_xforms[i]._33 = g_xforms[i]._44 = 1; }
    for (int r = 0; r < 16; r++) { g_vdef[r][0] = g_vdef[r][1] = g_vdef[r][2] = 0; g_vdef[r][3] = 1; }
    g_dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    /* opaque device object for title code that peeks at D3D__pDevice */
    static DWORD fake_dev[0x1000];
    *XD3D_PDEVICE = (DWORD)(uintptr_t)fake_dev;
    if (out) *out = fake_dev;
    CloseHandle(CreateThread(NULL, 0, vblank_thread, NULL, 0, NULL));
    LOG("D3D9 device ready: window %ux%u, internal %ux%u (scale %.0f)", d.BackBufferWidth, d.BackBufferHeight, iw, ih, g_rscale);
    return 0;
}

/* ---------------- export table ---------------- */
#define H(n) { #n, (void *)n }
#define HD(n) { "D3DDevice_" #n, (void *)n }
static const HookImpl g_d3d_hooks[] = {
    { "Direct3D_CreateDevice", (void *)Direct3D_CreateDevice },
    HD(SetRenderState_PSTextureModes), HD(SetRenderState_Simple), HD(SetRenderStateNotInline), HD(SetRenderState_EdgeAntiAlias),
    HD(SetRenderState_ShadowFunc), HD(SetRenderState_FogColor), HD(SetRenderState_CullMode), HD(SetRenderState_FrontFace),
    HD(SetRenderState_NormalizeNormals), HD(SetRenderState_TextureFactor), HD(SetRenderState_LineWidth), HD(SetRenderState_Dxt1NoiseEnable),
    HD(SetRenderState_ZBias), HD(SetRenderState_LogicOp), HD(SetRenderState_FillMode), HD(SetRenderState_BackFillMode),
    HD(SetRenderState_TwoSidedLighting), HD(SetRenderState_VertexBlend), HD(SetTextureState_TexCoordIndex), HD(SetTextureState_BumpEnv),
    HD(SetTextureState_BorderColor), HD(SetTextureState_ColorKeyColor), HD(SetTextureStageStateNotInline), HD(SetRenderState_ZEnable),
    HD(SetRenderState_StencilEnable), HD(SetRenderState_StencilFail), HD(SetRenderState_YuvEnable), HD(SetRenderState_OcclusionCullEnable),
    HD(SetRenderState_StencilCullEnable), HD(SetRenderState_RopZCmpAlwaysRead), HD(SetRenderState_RopZRead), HD(SetRenderState_DoNotCullUncompressed),
    HD(SetRenderState_MultiSampleMode), HD(SetRenderState_MultiSampleRenderTargetMode), HD(SetRenderState_MultiSampleAntiAlias),
    HD(SetRenderState_MultiSampleMask), HD(SetRenderState_SampleAlpha),
    HD(DrawVerticesUP), HD(DrawVertices), HD(DrawIndexedVertices), HD(DrawIndexedVerticesUP), HD(SetVertexData2f), HD(SetVertexData4f),
    HD(SetVertexDataColor), HD(Begin), HD(End), HD(CreateVertexShader), HD(SetVertexShaderConstant1), HD(SetVertexShaderConstant4),
    { "D3DDevice_SetVertexShaderConstantNotInline", (void *)SetVertexShaderConstantNotInline },
    { "D3DDevice_SetVertexShaderConstantNotInlineFast", (void *)SetVertexShaderConstantNotInline },
    HD(SetStreamSource), HD(SetVertexShader), HD(SetVertexShaderInput), HD(SetShaderConstantMode), HD(SetTransform), HD(GetTransform),
    HD(SetModelView), HD(GetProjectionViewportMatrix), HD(SetViewport), HD(GetViewportOffsetAndScale), HD(SetScissors), HD(SetScreenSpaceOffset),
    HD(SetTexture), HD(CreateTexture2), { "D3DTexture_GetSurfaceLevel2", (void *)GetSurfaceLevel2 }, { "D3DTexture_LockRect", (void *)Texture_LockRect },
    { "D3DSurface_LockRect", (void *)Surface_LockRect }, { "D3DSurface_GetDesc", (void *)Surface_GetDesc }, HD(CreateVertexBuffer2),
    { "D3DVertexBuffer_Lock2", (void *)VertexBuffer_Lock2 }, { "D3DPalette_Lock2", (void *)Palette_Lock2 },
    { "D3DResource_AddRef", (void *)Resource_AddRef }, { "D3DResource_Release", (void *)Resource_Release }, { "D3DResource_GetType", (void *)Resource_GetType },
    { "D3DResource_IsBusy", (void *)Resource_IsBusy }, { "D3DResource_Register", (void *)Resource_Register }, { "D3D_DestroyResource", (void *)DestroyResource },
    HD(SetRenderTarget), HD(GetBackBuffer2), HD(GetRenderTarget2), HD(GetDepthStencilSurface2), HD(CopyRects),
    { "Get2DSurfaceDesc", (void *)Get2DSurfaceDesc }, { "Lock2DSurface", (void *)Lock2DSurface },
    HD(CreatePixelShader), HD(DeletePixelShader), HD(SetPixelShader), HD(SetPixelShaderConstant),
    HD(BeginPush_4), HD(EndPush), HD(Clear), HD(Swap), HD(SetVerticalBlankCallback), HD(BlockUntilVerticalBlank), HD(InsertFence),
    HD(BlockOnFence), HD(IsBusy), HD(SetFlickerFilter), HD(SetSoftDisplayFilter), HD(SetGammaRamp),
    HD(GetDisplayFieldStatus), HD(GetDisplayMode), HD(PersistDisplay), { "D3D_AllocContiguousMemory", (void *)AllocContiguousMemory },
    { "D3DDevice_Release", (void *)Device_Release }, { "CDevice_KickOff", (void *)KickOff }, { "D3D_KickOffAndWaitForIdle", (void *)KickOff }, { "D3D_BlockOnTime", (void *)Nop2 },
    { "D3D_BlockOnResource", (void *)Nop1 }, { "D3D_SetFence", (void *)SetFence }, { "D3DDevice_MakeSpace", (void *)KickOff },
};
extern "C" const HookImpl *d3d_hooks(int *n) { *n = sizeof(g_d3d_hooks) / sizeof(g_d3d_hooks[0]); return g_d3d_hooks; }
