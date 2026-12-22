/* Xbox Direct3D 8 (XDK 5659) -> Direct3D 9 replacement: shared internals. */
#pragma once
#include "common.h"
#include <d3d9.h>
#include <vector>
#include <unordered_map>
#include <string>

/* ---- Xbox resource layout ---- */
struct XRes   { DWORD Common, Data, Lock; };
struct XPixC  { DWORD Common, Data, Lock, Format, Size; };
struct XSurf  { DWORD Common, Data, Lock, Format, Size; XPixC *Parent; };

#define XCOMMON_TYPE_MASK     0x00070000
#define XCOMMON_TYPE_VB       0x00000000
#define XCOMMON_TYPE_IB       0x00010000
#define XCOMMON_TYPE_PUSH     0x00020000
#define XCOMMON_TYPE_PALETTE  0x00030000
#define XCOMMON_TYPE_TEXTURE  0x00040000
#define XCOMMON_TYPE_SURFACE  0x00050000
#define XCOMMON_D3DCREATED    0x01000000

/* Format DWORD fields */
#define XFMT_CUBEMAP(f)   (((f) >> 2) & 1)
#define XFMT_DIM(f)       (((f) >> 4) & 0xF)
#define XFMT_FORMAT(f)    (((f) >> 8) & 0xFF)
#define XFMT_LEVELS(f)    (((f) >> 16) & 0xF)
#define XFMT_USIZE(f)     (((f) >> 20) & 0xF)
#define XFMT_VSIZE(f)     (((f) >> 24) & 0xF)
#define XFMT_PSIZE(f)     (((f) >> 28) & 0xF)

/* Xbox render state indices (XDK 5659) */
enum {
    XRS_PSALPHAINPUTS0 = 0, XRS_PSFINALCOMBINERINPUTSABCD = 8, XRS_PSFINALCOMBINERINPUTSEFG = 9,
    XRS_PSCONSTANT0_0 = 10, XRS_PSCONSTANT1_0 = 18, XRS_PSALPHAOUTPUTS0 = 26, XRS_PSRGBINPUTS0 = 34,
    XRS_PSCOMPAREMODE = 42, XRS_PSFINALCOMBINERCONSTANT0 = 43, XRS_PSFINALCOMBINERCONSTANT1 = 44,
    XRS_PSRGBOUTPUTS0 = 45, XRS_PSCOMBINERCOUNT = 53, XRS_PSTEXTUREMODES_PS = 54, XRS_PSDOTMAPPING = 55, XRS_PSINPUTTEXTURE = 56,
    XRS_ZFUNC = 57, XRS_ALPHAFUNC, XRS_ALPHABLENDENABLE, XRS_ALPHATESTENABLE, XRS_ALPHAREF, XRS_SRCBLEND, XRS_DESTBLEND,
    XRS_ZWRITEENABLE, XRS_DITHERENABLE, XRS_SHADEMODE, XRS_COLORWRITEENABLE, XRS_STENCILZFAIL, XRS_STENCILPASS, XRS_STENCILFUNC,
    XRS_STENCILREF, XRS_STENCILMASK, XRS_STENCILWRITEMASK, XRS_BLENDOP, XRS_BLENDCOLOR, XRS_SWATHWIDTH,
    XRS_POLYGONOFFSETZSLOPESCALE, XRS_POLYGONOFFSETZOFFSET, XRS_POINTOFFSETENABLE, XRS_WIREFRAMEOFFSETENABLE,
    XRS_SOLIDOFFSETENABLE, XRS_DEPTHCLIPCONTROL, XRS_STIPPLEENABLE,
    XRS_FOGENABLE = 92, XRS_FOGTABLEMODE, XRS_FOGSTART, XRS_FOGEND, XRS_FOGDENSITY, XRS_RANGEFOGENABLE,
    XRS_WRAP0, XRS_WRAP1, XRS_WRAP2, XRS_WRAP3, XRS_LIGHTING, XRS_SPECULARENABLE, XRS_LOCALVIEWER, XRS_COLORVERTEX,
    XRS_BACKSPECULARMATERIALSOURCE, XRS_BACKDIFFUSEMATERIALSOURCE, XRS_BACKAMBIENTMATERIALSOURCE, XRS_BACKEMISSIVEMATERIALSOURCE,
    XRS_SPECULARMATERIALSOURCE, XRS_DIFFUSEMATERIALSOURCE, XRS_AMBIENTMATERIALSOURCE, XRS_EMISSIVEMATERIALSOURCE,
    XRS_BACKAMBIENT, XRS_AMBIENT, XRS_POINTSIZE, XRS_POINTSIZE_MIN, XRS_POINTSPRITEENABLE, XRS_POINTSCALEENABLE,
    XRS_POINTSCALE_A, XRS_POINTSCALE_B, XRS_POINTSCALE_C, XRS_POINTSIZE_MAX, XRS_PATCHEDGESTYLE, XRS_PATCHSEGMENTS,
    XRS_SWAPFILTER, XRS_PRESENTATIONINTERVAL,
    XRS_PSTEXTUREMODES = 136, XRS_VERTEXBLEND, XRS_FOGCOLOR, XRS_FILLMODE, XRS_BACKFILLMODE, XRS_TWOSIDEDLIGHTING,
    XRS_NORMALIZENORMALS, XRS_ZENABLE, XRS_STENCILENABLE, XRS_STENCILFAIL, XRS_FRONTFACE, XRS_CULLMODE, XRS_TEXTUREFACTOR,
    XRS_ZBIAS, XRS_LOGICOP, XRS_EDGEANTIALIAS, XRS_MULTISAMPLEANTIALIAS, XRS_MULTISAMPLEMASK, XRS_MULTISAMPLEMODE,
    XRS_MULTISAMPLERENDERTARGETMODE, XRS_SHADOWFUNC, XRS_LINEWIDTH, XRS_SAMPLEALPHA, XRS_DXT1NOISEENABLE, XRS_YUVENABLE,
    XRS_OCCLUSIONCULLENABLE, XRS_STENCILCULLENABLE, XRS_ROPZCMPALWAYSREAD, XRS_ROPZREAD, XRS_DONOTCULLUNCOMPRESSED,
    XRS_MAX = 166
};
/* Xbox texture stage states */
enum {
    XTSS_ADDRESSU = 0, XTSS_ADDRESSV, XTSS_ADDRESSW, XTSS_MAGFILTER, XTSS_MINFILTER, XTSS_MIPFILTER, XTSS_MIPMAPLODBIAS,
    XTSS_MAXMIPLEVEL, XTSS_MAXANISOTROPY, XTSS_COLORKEYOP, XTSS_COLORSIGN, XTSS_ALPHAKILL,
    XTSS_COLOROP, XTSS_COLORARG0, XTSS_COLORARG1, XTSS_COLORARG2, XTSS_ALPHAOP, XTSS_ALPHAARG0, XTSS_ALPHAARG1, XTSS_ALPHAARG2,
    XTSS_RESULTARG, XTSS_TEXTURETRANSFORMFLAGS,
    XTSS_BUMPENVMAT00, XTSS_BUMPENVMAT01, XTSS_BUMPENVMAT11, XTSS_BUMPENVMAT10, XTSS_BUMPENVLSCALE, XTSS_BUMPENVLOFFSET,
    XTSS_TEXCOORDINDEX, XTSS_BORDERCOLOR, XTSS_COLORKEYCOLOR, XTSS_MAX = 32
};

/* The title's own D3D globals (inline XDK code writes these directly) */
#define XD3D_RENDERSTATE   ((DWORD *)XBOX_PTR(ADDR_D3D_RENDERSTATE))
#define XD3D_TEXTURESTATE  ((DWORD *)XBOX_PTR(ADDR_D3D_TEXTURESTATE))   /* [4][32] */
#define XD3D_DIRTYFLAGS    ((DWORD *)XBOX_PTR(ADDR_D3D_DIRTYFLAGS))
#define XD3D_PDEVICE       ((DWORD *)XBOX_PTR(ADDR_D3D_PDEVICE))
#define XD3D_SIMPLE_ENCODE ((DWORD *)XBOX_PTR(ADDR_D3D_SIMPLE_ENCODE))   /* push encodings of simple states 0..91 */

extern IDirect3DDevice9 *g_dev;
extern float g_rscale;   /* internal render scale (vertical) */
extern float g_rscale_x; /* horizontal: x4/3 more in the game's widescreen mode, whose 640-wide frame is anamorphic 16:9 */
extern int g_widescreen; /* the title created its device with D3DPRESENTFLAG_WIDESCREEN */

/* textures (d3d_tex.cpp) */
struct TexInfo { UINT w, h, d, levels; int cube; int fmt; int linear; UINT pitch; D3DFORMAT d3dfmt; int compressed; UINT bpp; };
bool xtex_info(DWORD Format, DWORD Size, TexInfo *ti);
IDirect3DBaseTexture9 *xtex_get(XPixC *t);
void xtex_mark_dirty(DWORD data);
void xtex_frame(void);
UINT xtex_level_offset(const TexInfo &ti, UINT level, UINT face);
UINT xtex_level_size(const TexInfo &ti, UINT level);
const char *xfmt_name(int f);

/* render targets */
struct RTEntry { DWORD data; UINT w, h; IDirect3DTexture9 *tex; IDirect3DSurface9 *surf; int is_depth; int fmt; uint64_t locked_hash; int locked; };
RTEntry *rt_find(DWORD data);
void rt_sync_writes(RTEntry *e, XPixC *p);   /* the title may have written into a render target it locked */

/* vertex shaders (d3d_vsh.cpp) */
struct VElem { int stream, offset, reg, xtype; };
struct XVShader {
    DWORD magic;
    std::vector<VElem> elems;
    std::vector<DWORD> program;   /* raw NV2A microcode, 4 DWORDs per instruction */
    int stream_count;
    IDirect3DVertexShader9 *vs;
    std::unordered_map<std::string, IDirect3DVertexDeclaration9 *> decls;
    UINT reg_mask;
};
IDirect3DVertexShader9 *vsh_compile(XVShader *s);
std::string vsh_to_hlsl(const DWORD *prog, int ninst, UINT reg_mask);

/* pixel shaders (d3d_psh.cpp) */
IDirect3DPixelShader9 *psh_get(const DWORD *rs);
void psh_constants(const DWORD *rs);

/* HLSL compile */
void *hlsl_compile(const char *src, const char *profile, const char *tag);
