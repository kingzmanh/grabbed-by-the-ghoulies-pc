/* Pixel side:
 *  - Xbox pixel shaders (NV2A register combiner programs, D3DPIXELSHADERDEF) -> HLSL
 *  - texture-stage-state emulation in HLSL when a programmable vertex shader is active (vs_3_0 needs ps_3_0)
 *  - plain D3D9 fixed function otherwise. */
#include "d3d_internal.h"
#include <string>

DWORD d3d_current_pshader();
static std::unordered_map<std::string, IDirect3DPixelShader9 *> g_ps_cache;

static const char *reg_name(int r) {
    switch (r) { case 0: return "zero"; case 1: return "cc0"; case 2: return "cc1"; case 3: return "fog"; case 4: return "v0"; case 5: return "v1";
    case 8: return "t0"; case 9: return "t1"; case 10: return "t2"; case 11: return "t3"; case 12: return "r0"; case 13: return "r1";
    case 14: return "v1r0"; case 15: return "efprod"; }
    return "zero";
}

/* input expression: 8-bit combiner input selector */
static std::string comb_input(DWORD sel, int alpha_portion) {
    int reg = sel & 0xF, chan = (sel >> 4) & 1, map = (sel >> 5) & 7;
    std::string v = reg_name(reg);
    if (alpha_portion) v += chan ? ".aaaa" : ".bbbb";
    else v += chan ? ".bbbb" : ".rgba";
    switch (map) {
    case 0: return "max(" + v + ",0)";
    case 1: return "(1-saturate(" + v + "))";
    case 2: return "(2*max(" + v + ",0)-1)";
    case 3: return "(-2*max(" + v + ",0)+1)";
    case 4: return "(max(" + v + ",0)-0.5)";
    case 5: return "(-max(" + v + ",0)+0.5)";
    case 6: return v;
    case 7: return "(-" + v + ")";
    }
    return v;
}
static std::string final_input(DWORD sel, int alpha) {
    int reg = sel & 0xF, chan = (sel >> 4) & 1, inv = (sel >> 5) & 1;
    std::string v = reg_name(reg);
    if (alpha) v += chan ? ".aaaa" : ".bbbb"; else v += chan ? ".aaaa" : ".rgba";
    v = "saturate(" + v + ")";
    return inv ? "(1-" + v + ")" : v;
}

static const char *out_map(int m) {
    switch (m) { case 1: return "(%s-0.5)"; case 2: return "(%s*2)"; case 3: return "((%s-0.5)*2)"; case 4: return "(%s*4)"; case 6: return "(%s*0.5)"; }
    return "(%s)";
}

/* Xbox per-stage COLORKEYOP (1 alpha=0, 2 rgba=0, 3 kill) against COLORKEYCOLOR, then ALPHAKILL (kill alpha==0) */
static std::string tex_kill_code(int stage, const char *var) {
    const DWORD *t = XD3D_TEXTURESTATE + stage * 32;
    DWORD ck = t[XTSS_COLORKEYOP], ak = t[XTSS_ALPHAKILL];
    std::string c; char b[256];
    if (ck >= 1 && ck <= 3) {
        const char *op = ck == 1 ? "%s.a = 0;" : ck == 2 ? "%s = 0;" : "discard;";
        char opb[64]; sprintf(opb, op, var);
        sprintf(b, " { float3 dk = abs(%s.rgb - KC[%d].rgb); if (max(dk.r, max(dk.g, dk.b)) < 2.0 / 255.0) { %s } }\n", var, stage, opb);
        c += b;
    }
    if (ak) { sprintf(b, " clip(%s.a - 0.5 / 255.0);\n", var); c += b; }
    return c;
}

static std::string tex_fetch(int stage, int mode, DWORD input_tex, int *sampler_kind) {
    char b[512];
    const char *tc[4] = { "IN.t0", "IN.t1", "IN.t2", "IN.t3" };
    *sampler_kind = 0;
    switch (mode) {
    case 0: sprintf(b, " t%d = 0;\n", stage); break;
    case 1: sprintf(b, " t%d = tex2Dproj(s%d, float4(%s.xy * TS[%d].xy, 0, %s.w));\n", stage, stage, tc[stage], stage, tc[stage]); break;
    case 2: sprintf(b, " t%d = tex2Dproj(s%d, float4(%s.xy * TS[%d].xy, 0, %s.w));\n", stage, stage, tc[stage], stage, tc[stage]); break;
    case 3: *sampler_kind = 1; sprintf(b, " t%d = texCUBE(s%d, %s.xyz);\n", stage, stage, tc[stage]); break;
    case 4: sprintf(b, " t%d = saturate(%s);\n", stage, tc[stage]); break;
    case 6: case 7: {
        int src = stage == 1 ? 0 : (int)((input_tex >> (stage == 2 ? 16 : 20)) & 3);
        sprintf(b, " { float2 duv = t%d.rg * 2 - 1; float2 uv = %s.xy * TS[%d].xy + float2(dot(duv, BM[%d].xz), dot(duv, BM[%d].yw)); t%d = tex2D(s%d, uv);%s }\n",
                src, tc[stage], stage, stage, stage, stage, stage, mode == 7 ? " t%d.rgb *= saturate(t0.b * BL[0].x + BL[0].y);" : "");
        if (mode == 7) { char c[600]; sprintf(c, b, stage); strcpy(b, c); }
        break; }
    default: sprintf(b, " t%d = float4(0,0,0,1); // texture mode %d not supported\n", stage, mode); break;
    }
    return b;
}

static const char *PS_HEADER =
    "float4 C0[8] : register(c0);\nfloat4 C1[8] : register(c8);\nfloat4 FC0 : register(c16);\nfloat4 FC1 : register(c17);\n"
    "float4 TS[4] : register(c18);\nfloat4 FOGP : register(c32);\nfloat4 FOGC : register(c22);\nfloat4 BM[4] : register(c23);\nfloat4 BL[4] : register(c27);\nfloat4 TF : register(c31);\nfloat4 KC[4] : register(c33);\n"
    "struct PIN { float4 d0 : COLOR0; float4 d1 : COLOR1; float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3; float fogf : FOG; };\n";

static std::string fog_factor_code(const DWORD *rs) {
    DWORD mode = rs[XRS_FOGTABLEMODE];
    std::string c = " float fd = IN.fogf, ff = fd;\n";
    if (mode == 1) c += " ff = exp(-fd * FOGP.z);\n";
    else if (mode == 2) c += " ff = exp(-(fd * FOGP.z) * (fd * FOGP.z));\n";
    else if (mode == 3) c += " ff = (FOGP.y - fd) / max(FOGP.y - FOGP.x, 1e-6);\n";
    c += " ff = saturate(ff);\n";
    return c;
}
static std::string combiner_hlsl(const DWORD *rs) {
    std::string s;
    DWORD modes = rs[XRS_PSTEXTUREMODES], count_flags = rs[XRS_PSCOMBINERCOUNT];
    int count = count_flags & 0xFF; if (count > 8) count = 8; if (count < 1) count = 1;
    int mux_msb = (count_flags >> 8) & 1, uniq_c0 = (count_flags >> 12) & 1, uniq_c1 = (count_flags >> 16) & 1;
    std::string fetch; int kinds[4];
    for (int st = 0; st < 4; st++) { int m = (modes >> (st * 5)) & 0x1F; fetch += tex_fetch(st, m, rs[XRS_PSINPUTTEXTURE], &kinds[st]); if (m) { char v[8]; sprintf(v, "t%d", st); fetch += tex_kill_code(st, v); } }
    s += PS_HEADER;
    for (int st = 0; st < 4; st++) { char b[64]; sprintf(b, "%s s%d : register(s%d);\n", kinds[st] ? "samplerCUBE" : "sampler2D", st, st); s += b; }
    s += "float4 main(PIN IN) : COLOR {\n float4 zero = 0, v0 = IN.d0, v1 = IN.d1, t0 = 0, t1 = 0, t2 = 0, t3 = 0, r0 = 0, r1 = 0, cc0, cc1, v1r0, efprod;\n";
    s += fog_factor_code(rs);
    s += " float4 fog = float4(FOGC.rgb, ff);\n";
    s += fetch;
    s += " r0.a = t0.a;\n";
    for (int i = 0; i < count; i++) {
        char b[2048];
        sprintf(b, " cc0 = C0[%d]; cc1 = C1[%d];\n", uniq_c0 ? i : 0, uniq_c1 ? i : 0); s += b;
        DWORD ri = rs[XRS_PSRGBINPUTS0 + i], ai = rs[XRS_PSALPHAINPUTS0 + i], ro = rs[XRS_PSRGBOUTPUTS0 + i], ao = rs[XRS_PSALPHAOUTPUTS0 + i];
        /* RGB */
        std::string A = comb_input(ri >> 24, 0), B = comb_input((ri >> 16) & 0xFF, 0), Cc = comb_input((ri >> 8) & 0xFF, 0), D = comb_input(ri & 0xFF, 0);
        int cd_r = ro & 0xF, ab_r = (ro >> 4) & 0xF, sum_r = (ro >> 8) & 0xF, fl = ro >> 12;
        int cd_dot = fl & 1, ab_dot = (fl >> 1) & 1, mux = (fl >> 2) & 1, map = (fl >> 3) & 7, ab_b2a = (fl >> 7) & 1, cd_b2a = (fl >> 6) & 1;
        std::string ab = ab_dot ? "dot((" + A + ").rgb, (" + B + ").rgb).xxxx" : "(" + A + ")*(" + B + ")";
        std::string cd = cd_dot ? "dot((" + Cc + ").rgb, (" + D + ").rgb).xxxx" : "(" + Cc + ")*(" + D + ")";
        char m1[600], m2[600], m3[900];
        sprintf(m1, out_map(map), ab.c_str()); sprintf(m2, out_map(map), cd.c_str());
        std::string sum = mux ? std::string("((") + (mux_msb ? "r0.a >= 0.5" : "frac(r0.a * 255 * 0.5) >= 0.5") + ") ? " + "(" + Cc + ")*(" + D + ") : (" + A + ")*(" + B + "))"
                              : "(" + ab + ") + (" + cd + ")";
        sprintf(m3, out_map(map), sum.c_str());
        sprintf(b, " { float4 xab = clamp(%s,-1,1), xcd = clamp(%s,-1,1), xsum = clamp(%s,-1,1);\n", m1, m2, m3); s += b;
        /* alpha */
        std::string aA = comb_input(ai >> 24, 1), aB = comb_input((ai >> 16) & 0xFF, 1), aC = comb_input((ai >> 8) & 0xFF, 1), aD = comb_input(ai & 0xFF, 1);
        int acd = ao & 0xF, aab = (ao >> 4) & 0xF, asum = (ao >> 8) & 0xF, afl = ao >> 12;
        int amux = (afl >> 2) & 1, amap = (afl >> 3) & 7;
        std::string aab_e = "(" + aA + ").a*(" + aB + ").a", acd_e = "(" + aC + ").a*(" + aD + ").a";
        std::string asum_e = amux ? std::string("((") + (mux_msb ? "r0.a >= 0.5" : "frac(r0.a * 255 * 0.5) >= 0.5") + ") ? " + acd_e + " : " + aab_e + ")" : "(" + aab_e + "+" + acd_e + ")";
        char n1[600], n2[600], n3[900];
        sprintf(n1, out_map(amap), aab_e.c_str()); sprintf(n2, out_map(amap), acd_e.c_str()); sprintf(n3, out_map(amap), asum_e.c_str());
        sprintf(b, "   float yab = clamp(%s,-1,1), ycd = clamp(%s,-1,1), ysum = clamp(%s,-1,1);\n", n1, n2, n3); s += b;
        if (ab_r) { sprintf(b, "   %s.rgb = xab.rgb;%s\n", reg_name(ab_r), ab_b2a ? (std::string(" ") + reg_name(ab_r) + ".a = xab.b;").c_str() : ""); s += b; }
        if (cd_r) { sprintf(b, "   %s.rgb = xcd.rgb;%s\n", reg_name(cd_r), cd_b2a ? (std::string(" ") + reg_name(cd_r) + ".a = xcd.b;").c_str() : ""); s += b; }
        if (sum_r) { sprintf(b, "   %s.rgb = xsum.rgb;\n", reg_name(sum_r)); s += b; }
        if (aab) { sprintf(b, "   %s.a = yab;\n", reg_name(aab)); s += b; }
        if (acd) { sprintf(b, "   %s.a = ycd;\n", reg_name(acd)); s += b; }
        if (asum) { sprintf(b, "   %s.a = ysum;\n", reg_name(asum)); s += b; }
        s += " }\n";
    }
    DWORD fabcd = rs[XRS_PSFINALCOMBINERINPUTSABCD], fefg = rs[XRS_PSFINALCOMBINERINPUTSEFG];
    if (fabcd || fefg) {
        int fflags = fefg & 0xFF;
        s += " cc0 = FC0; cc1 = FC1;\n";
        char b[1024];
        sprintf(b, " v1r0 = float4(%s + %s, 0); if (%d) v1r0.rgb = saturate(v1r0.rgb);\n",
                (fflags & 0x40) ? "(1-saturate(v1.rgb))" : "saturate(v1.rgb)", (fflags & 0x20) ? "(1-saturate(r0.rgb))" : "saturate(r0.rgb)", (fflags & 0x80) ? 1 : 0);
        s += b;
        std::string E = final_input(fefg >> 24, 0), F = final_input((fefg >> 16) & 0xFF, 0), G = final_input((fefg >> 8) & 0xFF, 1);
        s += " efprod = float4((" + E + ").rgb * (" + F + ").rgb, 0);\n";
        std::string A = final_input(fabcd >> 24, 0), B = final_input((fabcd >> 16) & 0xFF, 0), Cc = final_input((fabcd >> 8) & 0xFF, 0), D = final_input(fabcd & 0xFF, 0);
        s += " float4 o; o.rgb = (" + A + ").rgb * (" + B + ").rgb + (1 - (" + A + ").rgb) * (" + Cc + ").rgb + (" + D + ").rgb;\n";
        s += " o.a = (" + G + ").a;\n return o;\n}\n";
    } else if (rs[XRS_FOGENABLE]) s += " return float4(lerp(FOGC.rgb, saturate(r0.rgb), ff), saturate(r0.a));\n}\n";
    else s += " return saturate(r0);\n}\n";
    return s;
}

/* ---- texture stage state emulation ---- */
static std::string tss_arg(DWORD a, int alpha) {
    std::string v;
    switch (a & 0xF) { case 0: v = "IN.d0"; break; case 1: v = "cur"; break; case 2: v = "tex"; break; case 3: v = "TF"; break; case 4: v = "IN.d1"; break; case 5: v = "tmp"; break; default: v = "cur"; }
    if (a & 0x20) v = "(" + v + ").aaaa";
    if (a & 0x10) v = "(1-(" + v + "))";
    return v;
}
static std::string tss_op(DWORD op, const std::string &a1, const std::string &a2, const std::string &a0) {
    switch (op) {
    case 2: return a1; case 3: return a2;
    case 4: return a1 + "*" + a2; case 5: return "(" + a1 + "*" + a2 + ")*2"; case 6: return "(" + a1 + "*" + a2 + ")*4";
    case 7: return a1 + "+" + a2; case 8: return a1 + "+" + a2 + "-0.5"; case 9: return "(" + a1 + "+" + a2 + "-0.5)*2";
    case 10: return a1 + "-" + a2; case 11: return a1 + "+" + a2 + "-" + a1 + "*" + a2;
    case 12: return "lerp(" + a2 + "," + a1 + ",IN.d0.a)"; case 13: return "lerp(" + a2 + "," + a1 + ",cur.a)";
    case 14: return "lerp(" + a2 + "," + a1 + ",tex.a)"; case 15: return "lerp(" + a2 + "," + a1 + ",TF.a)";
    case 16: return a1 + "+" + a2 + "*(1-tex.a)";
    case 18: return "float4((" + a1 + ").rgb + (" + a1 + ").a*(" + a2 + ").rgb, (" + a1 + ").a)";
    case 19: return "float4((" + a1 + ").rgb*(" + a2 + ").rgb, (" + a1 + ").a + (" + a2 + ").a)";
    case 20: return "float4((" + a1 + ").rgb + (1-(" + a1 + ").a)*(" + a2 + ").rgb, (" + a1 + ").a)";
    case 21: return "float4((1-(" + a1 + ").rgb)*(" + a2 + ").rgb, (" + a1 + ").a + (" + a2 + ").a)";
    case 22: return "saturate(dot((" + a1 + ").rgb*2-1, (" + a2 + ").rgb*2-1)).xxxx";
    case 23: return a0 + "+" + a1 + "*" + a2;
    case 24: return "lerp(" + a2 + "," + a1 + "," + a0 + ")";
    }
    return a1;
}
static std::string tss_hlsl(const bool *has_tex, const int *cube) {
    std::string s = PS_HEADER;
    for (int st = 0; st < 4; st++) { char b[64]; sprintf(b, "%s s%d : register(s%d);\n", cube[st] ? "samplerCUBE" : "sampler2D", st, st); s += b; }
    s += "float4 main(PIN IN) : COLOR {\n float4 cur = IN.d0, tmp = 0, tex; float4 tcs[4] = { IN.t0, IN.t1, IN.t2, IN.t3 };\n";
    const DWORD *ts = XD3D_TEXTURESTATE;
    for (int st = 0; st < 4; st++) {
        const DWORD *t = ts + st * 32;
        DWORD cop = t[XTSS_COLOROP], aop = t[XTSS_ALPHAOP];
        if (cop <= 1) break;
        char b[256];
        int tci = t[XTSS_TEXCOORDINDEX] & 3;
        if (has_tex[st]) {
            if (cube[st]) sprintf(b, " tex = texCUBE(s%d, tcs[%d].xyz);\n", st, tci);
            else sprintf(b, " tex = tex2D(s%d, tcs[%d].xy * TS[%d].xy);\n", st, tci, st);
        } else sprintf(b, " tex = 1;\n");
        s += b;
        if (has_tex[st]) s += tex_kill_code(st, "tex");
        std::string c = tss_op(cop, tss_arg(t[XTSS_COLORARG1], 0), tss_arg(t[XTSS_COLORARG2], 0), tss_arg(t[XTSS_COLORARG0], 0));
        std::string a = aop <= 1 ? "cur" : tss_op(aop, tss_arg(t[XTSS_ALPHAARG1], 1), tss_arg(t[XTSS_ALPHAARG2], 1), tss_arg(t[XTSS_ALPHAARG0], 1));
        const char *dst = t[XTSS_RESULTARG] == 5 ? "tmp" : "cur";
        s += " { float4 rc = " + c + "; float4 ra = " + a + "; " + dst + " = saturate(float4(rc.rgb, ra.a)); }\n";
    }
    if (XD3D_RENDERSTATE[XRS_SPECULARENABLE]) s += " cur.rgb = saturate(cur.rgb + IN.d1.rgb);\n";
    if (XD3D_RENDERSTATE[XRS_FOGENABLE]) { s += fog_factor_code(XD3D_RENDERSTATE); s += " cur.rgb = lerp(FOGC.rgb, cur.rgb, ff);\n"; }
    s += " return cur;\n}\n";
    return s;
}

int g_last_ps_idx = -1; static std::unordered_map<std::string, int> g_ps_idx;
static IDirect3DPixelShader9 *compile_ps(const std::string &src, const char *profile) {
    auto it = g_ps_cache.find(src + profile);
    if (it != g_ps_cache.end()) { g_last_ps_idx = g_ps_idx[src + profile]; return it->second; }
    { static int nps; g_ps_idx[src + profile] = nps; g_last_ps_idx = nps; static int dump = -1; if (dump < 0) dump = ini_int(L"debug", L"dump_shaders", 0);
      if (dump) { char fn[64]; sprintf(fn, "shaders/ps_%04d.hlsl", nps); CreateDirectoryA("shaders", NULL); FILE *f = fopen(fn, "w"); if (f) { fputs(src.c_str(), f); fclose(f); } } nps++; }
    void *bc = hlsl_compile(src.c_str(), profile, "xps");
    IDirect3DPixelShader9 *ps = nullptr;
    if (bc) { g_dev->CreatePixelShader((const DWORD *)bc, &ps); free(bc); }
    g_ps_cache[src + profile] = ps;
    return ps;
}

static void col4(DWORD c, float *f) { f[0] = ((c >> 16) & 255) / 255.f; f[1] = ((c >> 8) & 255) / 255.f; f[2] = (c & 255) / 255.f; f[3] = (c >> 24) / 255.f; }

extern XPixC *d3d_bound_texture(int stage);

void psh_bind(int programmable_vs) {
    const DWORD *rs = XD3D_RENDERSTATE;
    float consts[37][4] = {};
    /* texcoord scale for linear (rectangle) textures: Xbox addresses them in texels */
    bool has_tex[4]; int cube[4];
    for (int st = 0; st < 4; st++) {
        XPixC *t = d3d_bound_texture(st);
        has_tex[st] = t != nullptr; cube[st] = t ? XFMT_CUBEMAP(t->Format) : 0;
        consts[18 + st][0] = consts[18 + st][1] = 1; consts[18 + st][2] = consts[18 + st][3] = 1;
        if (t && t->Size) {
            UINT w = (t->Size & 0xFFF) + 1, h = ((t->Size >> 12) & 0xFFF) + 1;
            consts[18 + st][0] = 1.0f / w; consts[18 + st][1] = 1.0f / h;
        }
        const DWORD *ts = XD3D_TEXTURESTATE + st * 32;
        memcpy(&consts[23 + st][0], &ts[XTSS_BUMPENVMAT00], 4); memcpy(&consts[23 + st][1], &ts[XTSS_BUMPENVMAT01], 4);
        memcpy(&consts[23 + st][2], &ts[XTSS_BUMPENVMAT10], 4); memcpy(&consts[23 + st][3], &ts[XTSS_BUMPENVMAT11], 4);
        memcpy(&consts[27 + st][0], &ts[XTSS_BUMPENVLSCALE], 4); memcpy(&consts[27 + st][1], &ts[XTSS_BUMPENVLOFFSET], 4);
        col4(ts[XTSS_COLORKEYCOLOR], consts[33 + st]);
        if ((ts[XTSS_COLORKEYOP] || ts[XTSS_ALPHAKILL]) && has_tex[st]) { static int nl; if (nl++ < 8 && ini_int(L"debug", L"verbose", 0)) LOG("ps: stage %d colorkeyop=%lu key=%08lX alphakill=%lu", st, ts[XTSS_COLORKEYOP], ts[XTSS_COLORKEYCOLOR], ts[XTSS_ALPHAKILL]); }
    }
    col4(rs[XRS_FOGCOLOR], consts[22]);
    col4(rs[XRS_TEXTUREFACTOR], consts[31]);
    memcpy(&consts[32][0], &rs[XRS_FOGSTART], 4); memcpy(&consts[32][1], &rs[XRS_FOGEND], 4); memcpy(&consts[32][2], &rs[XRS_FOGDENSITY], 4);
    memcpy(&consts[32][0], &rs[XRS_FOGSTART], 4); memcpy(&consts[32][1], &rs[XRS_FOGEND], 4); memcpy(&consts[32][2], &rs[XRS_FOGDENSITY], 4);
    const char *profile = programmable_vs ? "ps_3_0" : "ps_2_a";
    IDirect3DPixelShader9 *ps = nullptr;
    /* cheap key over everything that shapes the generated program */
    uint64_t key = 1469598103934665603ull;
    auto mix = [&](DWORD v) { key ^= v; key *= 1099511628211ull; };
    DWORD pso = d3d_current_pshader();
    mix(pso ? 1 : 2); mix(programmable_vs); mix(rs[XRS_FOGENABLE]); mix(rs[XRS_FOGTABLEMODE]); mix(rs[XRS_SPECULARENABLE]);
    for (int st = 0; st < 4; st++) { const DWORD *ts = XD3D_TEXTURESTATE + st * 32; mix((has_tex[st] ? 1 : 0) | (cube[st] ? 2 : 0) | (ts[XTSS_COLORKEYOP] << 4) | ((ts[XTSS_ALPHAKILL] ? 1 : 0) << 8)); }
    if (pso) { for (int i = 0; i < 10; i++) mix(rs[i]); for (int i = 26; i < 43; i++) mix(rs[i]); for (int i = 45; i < 57; i++) mix(rs[i]); mix(rs[XRS_PSTEXTUREMODES]); }
    else if (programmable_vs) { const DWORD *ts = XD3D_TEXTURESTATE; for (int st = 0; st < 4; st++) { for (int i = XTSS_COLOROP; i <= XTSS_RESULTARG; i++) mix(ts[st * 32 + i]); mix(ts[st * 32 + XTSS_TEXCOORDINDEX]); } }
    static std::unordered_map<uint64_t, IDirect3DPixelShader9 *> s_bykey;
    auto kit = s_bykey.find(key);
    bool have = kit != s_bykey.end();
    if (have) ps = kit->second;
    if (pso) {
        if (!have) { ps = compile_ps(combiner_hlsl(rs), profile); s_bykey[key] = ps; }
        for (int i = 0; i < 8; i++) { col4(rs[XRS_PSCONSTANT0_0 + i], consts[i]); col4(rs[XRS_PSCONSTANT1_0 + i], consts[8 + i]); }
        col4(rs[XRS_PSFINALCOMBINERCONSTANT0], consts[16]); col4(rs[XRS_PSFINALCOMBINERCONSTANT1], consts[17]);
    } else if (programmable_vs) {
        if (!have) { ps = compile_ps(tss_hlsl(has_tex, cube), profile); s_bykey[key] = ps; }
    }
    static int force = -1; if (force < 0) { wchar_t ini[MAX_PATH]; swprintf(ini, MAX_PATH, L"%s\\" GAME_INI, g_exe_dir); force = GetPrivateProfileIntW(L"debug", L"force_red", 0, ini); }
    if (force == 1 && programmable_vs) ps = compile_ps("float4 main() : COLOR { return float4(1,0,0,1); }", "ps_3_0");
    if (force == 2 && programmable_vs) ps = compile_ps("sampler2D s0 : register(s0); float4 main(float4 t0 : TEXCOORD0) : COLOR { return float4(tex2D(s0, t0.xy).rgb, 1) + float4(frac(t0.xy),0,0)*0.5; }", "ps_3_0");
    if (force == 3 && programmable_vs) ps = compile_ps("float4 main(float4 d0 : COLOR0) : COLOR { return float4(d0.rgb, 1); }", "ps_3_0");
    g_dev->SetPixelShader(ps);
    if (ps) g_dev->SetPixelShaderConstantF(0, &consts[0][0], 37);
}
