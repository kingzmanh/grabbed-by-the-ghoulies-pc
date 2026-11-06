/* NV2A vertex program microcode (as produced by the XDK shader assembler) -> HLSL vs_3_0.
 * Field layout of the 128-bit instruction words follows the publicly documented NV2A VSH format. */
#include "d3d_internal.h"
#include <d3dcompiler.h>
#include <string>

static inline uint32_t fld(const DWORD *w, int word, int lo, int bits) { return (w[word] >> lo) & ((1u << bits) - 1); }

enum { MAC_NOP, MAC_MOV, MAC_MUL, MAC_ADD, MAC_MAD, MAC_DP3, MAC_DPH, MAC_DP4, MAC_DST, MAC_MIN, MAC_MAX, MAC_SLT, MAC_SGE, MAC_ARL };
enum { ILU_NOP, ILU_MOV, ILU_RCP, ILU_RCC, ILU_RSQ, ILU_EXP, ILU_LOG, ILU_LIT };

static const char *SW = "xyzw";

static std::string src_operand(const DWORD *w, int which) {
    int mux, reg, neg, sx, sy, sz, sw;
    int cidx = fld(w, 1, 13, 8), vidx = fld(w, 1, 9, 4), a0x = fld(w, 3, 1, 1);
    if (which == 0) { neg = fld(w, 1, 8, 1); sx = fld(w, 1, 6, 2); sy = fld(w, 1, 4, 2); sz = fld(w, 1, 2, 2); sw = fld(w, 1, 0, 2); reg = fld(w, 2, 28, 4); mux = fld(w, 2, 26, 2); }
    else if (which == 1) { neg = fld(w, 2, 25, 1); sx = fld(w, 2, 23, 2); sy = fld(w, 2, 21, 2); sz = fld(w, 2, 19, 2); sw = fld(w, 2, 17, 2); reg = fld(w, 2, 13, 4); mux = fld(w, 2, 11, 2); }
    else { neg = fld(w, 2, 10, 1); sx = fld(w, 2, 8, 2); sy = fld(w, 2, 6, 2); sz = fld(w, 2, 4, 2); sw = fld(w, 2, 2, 2); reg = (fld(w, 2, 0, 2) << 2) | fld(w, 3, 30, 2); mux = fld(w, 3, 28, 2); }
    char base[64];
    if (mux == 1) { if (reg == 12) strcpy(base, "opos"); else sprintf(base, "r%d", reg); }
    else if (mux == 2) sprintf(base, "v%d", vidx);
    else if (mux == 3) { if (a0x) sprintf(base, "C(a0 + %d)", cidx); else sprintf(base, "c[%d]", cidx); }
    else strcpy(base, "float4(0,0,0,0)");
    char out[96];
    sprintf(out, "%s%s.%c%c%c%c", neg ? "-" : "", base, SW[sx], SW[sy], SW[sz], SW[sw]);
    return out;
}

static std::string mask_str(int m) { std::string s; if (m & 8) s += 'x'; if (m & 4) s += 'y'; if (m & 2) s += 'z'; if (m & 1) s += 'w'; return s; }

static const char *out_name(int addr) {
    switch (addr) { case 0: return "opos"; case 3: return "od0"; case 4: return "od1"; case 5: return "ofog"; case 6: return "opts";
    case 7: return "ob0"; case 8: return "ob1"; case 9: return "ot0"; case 10: return "ot1"; case 11: return "ot2"; case 12: return "ot3"; }
    return nullptr;
}

std::string vsh_to_hlsl(const DWORD *prog, int ninst, UINT reg_mask) {
    std::string s;
    s += "float4 c[192] : register(c0);\nfloat4 vdef[16] : register(c192);\nfloat4 vpscale : register(c208);\nfloat4 vpoff : register(c209);\n";
    s += "float4 C(int i) { return c[clamp(i, 0, 191)]; }\n";
    s += "struct VIN {\n";
    for (int r = 0; r < 16; r++) if (reg_mask & (1u << r)) { char b[64]; sprintf(b, " float4 v%d : TEXCOORD%d;\n", r, r); s += b; }
    s += " float4 dummy_ : TEXCOORD15;\n};\n";
    s += "struct VOUT { float4 pos : POSITION; float4 d0 : COLOR0; float4 d1 : COLOR1; float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1;"
         " float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3; float fog : FOG; float pts : PSIZE; };\n";
    s += "VOUT main(VIN IN) {\n";
    for (int r = 0; r < 16; r++) { char b[96]; if (reg_mask & (1u << r)) sprintf(b, " float4 v%d = IN.v%d;\n", r, r); else sprintf(b, " float4 v%d = vdef[%d];\n", r, r); s += b; }
    s += " float4 r0=0,r1=0,r2=0,r3=0,r4=0,r5=0,r6=0,r7=0,r8=0,r9=0,r10=0,r11=0;\n"
         " float4 opos=float4(0,0,0,1), od0=float4(0,0,0,1), od1=float4(0,0,0,1), ofog=0, opts=0, ob0=0, ob1=0;\n"
         " float4 ot0=float4(0,0,0,1), ot1=float4(0,0,0,1), ot2=float4(0,0,0,1), ot3=float4(0,0,0,1);\n"
         " int a0 = 0; float4 mres, ires;\n";
    for (int i = 0; i < ninst; i++) {
        const DWORD *w = prog + i * 4;
        int ilu = fld(w, 1, 25, 3), mac = fld(w, 1, 21, 4);
        int mac_mask = fld(w, 3, 24, 4), out_r = fld(w, 3, 20, 4), ilu_mask = fld(w, 3, 16, 4), o_mask = fld(w, 3, 12, 4);
        int orb = fld(w, 3, 11, 1), oaddr = fld(w, 3, 3, 8), omux = fld(w, 3, 2, 1);
        std::string A = src_operand(w, 0), B = src_operand(w, 1), Cc = src_operand(w, 2);
        char b[512];
        if (mac != MAC_NOP) {
            switch (mac) {
            case MAC_MOV: sprintf(b, " mres = %s;\n", A.c_str()); break;
            case MAC_MUL: sprintf(b, " mres = %s * %s;\n", A.c_str(), B.c_str()); break;
            case MAC_ADD: sprintf(b, " mres = %s + %s;\n", A.c_str(), Cc.c_str()); break;
            case MAC_MAD: sprintf(b, " mres = %s * %s + %s;\n", A.c_str(), B.c_str(), Cc.c_str()); break;
            case MAC_DP3: sprintf(b, " mres = dot((%s).xyz, (%s).xyz).xxxx;\n", A.c_str(), B.c_str()); break;
            case MAC_DPH: sprintf(b, " mres = (dot((%s).xyz, (%s).xyz) + (%s).w).xxxx;\n", A.c_str(), B.c_str(), B.c_str()); break;
            case MAC_DP4: sprintf(b, " mres = dot(%s, %s).xxxx;\n", A.c_str(), B.c_str()); break;
            case MAC_DST: sprintf(b, " mres = float4(1, (%s).y * (%s).y, (%s).z, (%s).w);\n", A.c_str(), B.c_str(), A.c_str(), B.c_str()); break;
            case MAC_MIN: sprintf(b, " mres = min(%s, %s);\n", A.c_str(), B.c_str()); break;
            case MAC_MAX: sprintf(b, " mres = max(%s, %s);\n", A.c_str(), B.c_str()); break;
            case MAC_SLT: sprintf(b, " mres = (%s < %s) ? 1.0 : 0.0;\n", A.c_str(), B.c_str()); break;
            case MAC_SGE: sprintf(b, " mres = (%s >= %s) ? 1.0 : 0.0;\n", A.c_str(), B.c_str()); break;
            case MAC_ARL: sprintf(b, " mres = %s;\n", A.c_str()); break;
            default: sprintf(b, " mres = 0; // mac op %d\n", mac);
            }
            s += b;
        }
        if (ilu != ILU_NOP) {
            switch (ilu) {
            case ILU_MOV: sprintf(b, " ires = %s;\n", Cc.c_str()); break;
            case ILU_RCP: sprintf(b, " { float t = (%s).x; ires = ((t == 1.0) ? 1.0 : 1.0 / t).xxxx; }\n", Cc.c_str()); break;
            case ILU_RCC: sprintf(b, " { float t = 1.0 / (%s).x; float at = abs(t); at = clamp(at, 5.42101e-20, 1.84467e19); ires = (t < 0 ? -at : at).xxxx; }\n", Cc.c_str()); break;
            case ILU_RSQ: sprintf(b, " ires = rsqrt(abs((%s).x)).xxxx;\n", Cc.c_str()); break;
            case ILU_EXP: sprintf(b, " { float t = (%s).x; ires = float4(exp2(floor(t)), frac(t), exp2(t), 1); }\n", Cc.c_str()); break;
            case ILU_LOG: sprintf(b, " { float t = abs((%s).x); float e = floor(log2(t)); ires = float4(e, t / exp2(e), log2(t), 1); }\n", Cc.c_str()); break;
            case ILU_LIT: sprintf(b, " { float4 t = %s; float p = clamp(t.w, -128.0, 128.0); ires = float4(1, max(t.x, 0), (t.x > 0) ? pow(max(t.y, 1e-30), p) : 0, 1); }\n", Cc.c_str()); break;
            default: sprintf(b, " ires = 0; // ilu op %d\n", ilu);
            }
            s += b;
        }
        /* writes */
        if (mac == MAC_ARL) s += " a0 = (int)floor(mres.x + 0.0001);\n";
        else if (mac != MAC_NOP && mac_mask) {
            if (out_r == 12) { /* r12 is read-only alias of oPos; ignore */ }
            else { sprintf(b, " r%d.%s = mres.%s;\n", out_r, mask_str(mac_mask).c_str(), mask_str(mac_mask).c_str()); s += b; }
        }
        if (ilu != ILU_NOP && ilu_mask) {
            int ir = (mac != MAC_NOP) ? 1 : out_r;
            if (ir != 12) { sprintf(b, " r%d.%s = ires.%s;\n", ir, mask_str(ilu_mask).c_str(), mask_str(ilu_mask).c_str()); s += b; }
        }
        if (o_mask) {
            const char *res = omux ? "ires" : "mres";
            if ((omux && ilu != ILU_NOP) || (!omux && mac != MAC_NOP && mac != MAC_ARL)) {
                if (orb) {
                    const char *on = out_name(oaddr);
                    if (on) { sprintf(b, " %s.%s = %s.%s;\n", on, mask_str(o_mask).c_str(), res, mask_str(o_mask).c_str()); s += b; }
                } else { sprintf(b, " // write to constant c[%d] ignored\n", oaddr); s += b; }
            }
        }
        if (fld(w, 3, 0, 1)) break;
    }
    /* Xbox shaders emit screen-space positions (XDK appends a viewport scale/offset using c[58]/c[59]);
     * undo that so D3D9 receives clip space. */
    s += " float4 p = opos;\n"
         " p.xy = (p.xy - vpoff.xy) / vpscale.xy;\n"
         " p.z = (p.z - vpoff.z) / vpscale.z;\n"
         " p.xyz *= p.w;\n"
         " VOUT o; o.pos = p; o.d0 = saturate(od0); o.d1 = saturate(od1); o.t0 = ot0; o.t1 = ot1; o.t2 = ot2; o.t3 = ot3;\n"
         " o.fog = ofog.x; o.pts = opts.x; return o;\n}\n";
    return s;
}

typedef HRESULT (WINAPI *D3DCompile_t)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);
void *hlsl_compile(const char *src, const char *profile, const char *tag) {
    static D3DCompile_t comp;
    if (!comp) { HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll"); if (m) comp = (D3DCompile_t)GetProcAddress(m, "D3DCompile"); if (!comp) fatal("d3dcompiler_47.dll missing"); }
    ID3DBlob *code = nullptr, *err = nullptr;
    HRESULT hr = comp(src, strlen(src), tag, NULL, NULL, "main", profile, D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &err);
    if (FAILED(hr)) {
        LOG("HLSL compile failed (%s): %s", tag, err ? (const char *)err->GetBufferPointer() : "?");
        LOG("---- source ----\n%s", src);
        if (err) err->Release();
        return nullptr;
    }
    if (err) err->Release();
    size_t n = code->GetBufferSize(); void *p = malloc(n); memcpy(p, code->GetBufferPointer(), n); code->Release();
    return p;
}

IDirect3DVertexShader9 *vsh_compile(XVShader *s) {
    if (s->vs) return s->vs;
    int ninst = (int)s->program.size() / 4;
    std::string src = vsh_to_hlsl(s->program.data(), ninst, s->reg_mask);
    static int dump = -1; if (dump < 0) dump = ini_int(L"debug", L"dump_shaders", 0);
    if (dump) { char fn[64]; sprintf(fn, "shaders/vs_%08X.hlsl", (unsigned)(uintptr_t)s); CreateDirectoryA("shaders", NULL);
      FILE *f = fopen(fn, "w"); if (f) { fputs(src.c_str(), f); fputs("/* raw:", f);
        for (size_t i = 0; i < s->program.size(); i++) fprintf(f, "%s%08lX", i % 4 ? " " : "\n", s->program[i]); fputs(" */\n", f); fclose(f); } }
    void *bc = hlsl_compile(src.c_str(), "vs_3_0", "xvs");
    if (!bc) return nullptr;
    g_dev->CreateVertexShader((const DWORD *)bc, &s->vs);
    free(bc);
    return s->vs;
}
