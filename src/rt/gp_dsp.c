/* Native GP DSP: Microsoft's resident GP program + the title's effects image (I3DL2 reverb, 3D crosstalk,
 * mixdown). Neither is stored in the port: the resident program is read from the title's own DSound library
 * (in default.xbe) and the effects image is the one the title passes to DownloadEffectsImage, decrypted here
 * with the XDK's own scheme. Each P-memory instruction is decoded once, the first time it runs, into a table of
 * DSP56300 instruction handlers that the frame loop calls directly. This file is the runtime they run on:
 * DSP memory, the DMA unit (scratch memory for delay lines), the frame handshake and the 32 mixbins in /
 * speaker channels out.
 * DSP56300 instruction semantics: dsp/dsp_cpu_impl.inc + dsp_emu.c.inc (xemu, GPL-2). */
#include "dsp/dsp_shim.h"
#include "dsp/dsp_dma.h"
#include "dsp/dsp_cpu_impl.inc"
#include "dsp/dsp_dma_impl.inc"
#include <windows.h>
#include <math.h>
#include "../game_config.h"

void logf_(const char *fmt, ...);
#define GLOG(...) logf_(__VA_ARGS__)

#define INTERRUPT_START_FRAME (1 << 1)
#define INTERRUPT_DMA_EOL (1 << 7)
#define GP_SCRATCH_SIZE 0x80000
#define GP_MIXBUF 0x1400

static struct {
    dsp_core_t core;
    DSPDMAState dma;
    uint32_t interrupts;
    uint8_t *scratch;
    int ready;
    unsigned fallback_count;
} g_gp;

/* ---- system-memory side of the DMA unit: scratch (identity mapped) and FIFOs ---- */
static void gp_scratch_rw(void *o, uint8_t *ptr, uint32_t addr, size_t len, bool dir) {
    if (addr + len > GP_SCRATCH_SIZE) { static int n; if (n++ < 5) GLOG("gp: scratch access out of range %X+%X", addr, (unsigned)len); return; }
    if (dir) memcpy(g_gp.scratch + addr, ptr, len); else memcpy(ptr, g_gp.scratch + addr, len);
}
static void gp_fifo_rw(void *o, uint8_t *ptr, unsigned idx, size_t len, bool dir) { if (!dir) memset(ptr, 0, len); }
static uint32_t gp_dma_mem_read(void *o, int space, uint32_t addr) { return dsp56k_read_memory(&g_gp.core, space, addr); }
static void gp_dma_mem_write(void *o, int space, uint32_t addr, uint32_t v) { dsp56k_write_memory(&g_gp.core, space, addr, v); }

/* ---- peripherals (X:$FFFFxx) ---- */
static uint32_t gp_read_periph(dsp_core_t *core, uint32_t address) {
    switch (address) {
    case 0xFFFFB3: return 0;
    case 0xFFFFC5: return g_gp.interrupts | (g_gp.dma.eol ? INTERRUPT_DMA_EOL : 0);
    case 0xFFFFD4: return dsp_dma_read(&g_gp.dma, DMA_NEXT_BLOCK);
    case 0xFFFFD5: return dsp_dma_read(&g_gp.dma, DMA_START_BLOCK);
    case 0xFFFFD6: return dsp_dma_read(&g_gp.dma, DMA_CONTROL);
    case 0xFFFFD7: return dsp_dma_read(&g_gp.dma, DMA_CONFIGURATION);
    }
    return 0xababa;
}
static void gp_write_periph(dsp_core_t *core, uint32_t address, uint32_t value) {
    switch (address) {
    case 0xFFFFC4: if (value & 1) core->is_idle = true; break;
    case 0xFFFFC5: g_gp.interrupts &= ~value; if (value & INTERRUPT_DMA_EOL) g_gp.dma.eol = false; break;
    case 0xFFFFD4: dsp_dma_write(&g_gp.dma, DMA_NEXT_BLOCK, value); break;
    case 0xFFFFD5: dsp_dma_write(&g_gp.dma, DMA_START_BLOCK, value); break;
    case 0xFFFFD6: dsp_dma_write(&g_gp.dma, DMA_CONTROL, value); break;
    case 0xFFFFD7: dsp_dma_write(&g_gp.dma, DMA_CONFIGURATION, value); break;
    }
}

/* ---- the program: a handler per P word, decoded when the image is loaded ---- */
/* a pc outside P memory (never seen with this program) runs from the live word */
static void gp_live_step(dsp_core_t *dsp) {
    dsp->cur_inst = read_memory_p(dsp, dsp->pc);
    dsp->cur_inst_len = 1; dsp->instr_cycle = 2;
    if (dsp->cur_inst < 0x100000) {
        const OpcodeEntry *op = lookup_opcode(dsp->cur_inst);
        if (op->emu_func) op->emu_func(dsp); else emu_undefined(dsp);
    } else opcodes_parmove[(dsp->cur_inst >> 20) & BITMASK(4)](dsp);
}
static void gp_fallback_step(dsp_core_t *dsp) {
    if (g_gp.fallback_count++ < 20) GLOG("gp: pc %04X outside P memory", dsp->pc);
    gp_live_step(dsp);
}
/* the program patches itself once (the effects loader rewrites P:0x171), so each step checks that P still
 * holds the word its handler was decoded from and decodes it again if not */
typedef void (*gp_handler_t)(dsp_core_t *);
static struct { uint32_t word; gp_handler_t h; } g_tab[DSP_PRAM_SIZE];
static gp_handler_t gp_decode(uint32_t w) {
    if (w >= 0x100000) return opcodes_parmove[(w >> 20) & BITMASK(4)];
    const OpcodeEntry *op = lookup_opcode(w);
    return op && op->emu_func ? op->emu_func : emu_undefined;
}
/* P memory also holds data words: a pc's handler is decoded the first time it executes */
static void gp_translate(void) { memset(g_tab, 0, sizeof g_tab); }
static int gp_run_native(dsp_core_t *dsp, int budget) {
    for (;;) {
        uint32_t pc = dsp->pc;
        if (pc < DSP_PRAM_SIZE) {
            uint32_t w = dsp->pram[pc];
            if (g_tab[pc].word != w || !g_tab[pc].h) { g_tab[pc].word = w; g_tab[pc].h = gp_decode(w); }
            dsp->cur_inst = w; dsp->cur_inst_len = 1; dsp->instr_cycle = 2;
            g_tab[pc].h(dsp);
        } else gp_fallback_step(dsp);
        dsp_postexecute_update_pc(dsp);
        dsp_postexecute_interrupts(dsp);
        if (dsp->is_idle) return 0;
        if (--budget <= 0) return -1;
    }
}

static int gp_frame(void) {
    g_gp.interrupts |= INTERRUPT_START_FRAME;
    g_gp.core.is_idle = false;
    return gp_run_native(&g_gp.core, 400000);
}

/* ---- the title's effects image: XDK DSound decryption (0x1C9679 setup, 0x1CF18A/0x1CF1B7 decrypt, 0x1CF111 LFSR) */
static uint32_t g_lfsr0, g_lfsr1;
static void lfsr_step(uint32_t p1, uint32_t p2, uint8_t out[8]) {
    if (!p1 && !p2) { p1 = g_lfsr0; p2 = g_lfsr1; }
    g_lfsr0 = (p1 >> 1) | (p2 << 31);
    g_lfsr1 = ((((((p1 << 2) ^ p1) << 1) ^ p1) << 28 ^ p2) & 0x80000000u) | (p2 >> 1);
    if (out) { memcpy(out, &g_lfsr0, 4); memcpy(out + 4, &g_lfsr1, 4); }
}
static void base_key(uint8_t out[8]) {
    lfsr_step(0x49de12ba, 0x7fa49bca, NULL);
    for (int i = 0; i < 0x50; i++) lfsr_step(0, 0, out);
}
static void decrypt(const uint8_t key[8], uint8_t *data, uint32_t n) {
    uint8_t lc[8], t[8]; uint32_t a, b;
    base_key(lc); memcpy(&a, lc, 4); memcpy(&b, lc + 4, 4); lfsr_step(a, b, NULL);
    for (uint32_t i = 0; i < n; i++) {
        int b2 = lc[i & 7], c3 = (int8_t)key[i & 7];
        lfsr_step(0, 0, t);
        data[i] = (uint8_t)(b2 ^ t[0] ^ ((data[i] - c3 * b2) & 0xFF));
    }
}
/* a decrypted copy laid out like the image (header dwords at 0x800, body at 0x818), or NULL */
static uint8_t *decrypt_image(const uint8_t *img, uint32_t sz) {
    if (!img || sz < 0x830 || sz > GP_SCRATCH_SIZE / 2) return NULL;
    uint8_t *o = (uint8_t *)malloc(sz); if (!o) return NULL;
    memcpy(o, img, sz);
    uint32_t h[6]; memcpy(h, o + 0x800, sizeof h);
    uint8_t *body = o + 0x818; uint32_t blen = sz - 0x818;
    uint32_t toff = (h[3] + h[1]) * 4, n;
    if (toff + 4 > blen) { free(o); return NULL; }
    memcpy(&n, body + toff, 4);
    if (!n || n > 64) { free(o); return NULL; }
    uint32_t tsize = (n - 1) * 0x20 + 0x28, koff = toff + tsize;
    if (koff + n * 8 > blen) { free(o); return NULL; }
    uint8_t bk[8], keys[64 * 8]; base_key(bk);
    memcpy(keys, body + koff, n * 8); decrypt(bk, keys, n * 8);
    uint32_t pos = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t d[8]; memcpy(d, body + toff + 8 + i * 0x20, sizeof d);
        if (d[1] > blen - pos) { free(o); return NULL; }
        decrypt(keys + i * 8, body + pos, d[1]); pos += d[1];
    }
    return o;
}

/* Microsoft's resident GP program inside the title's DSound library (XDK 5659), as DSound uploads it */
#define GP_RESIDENT_ADDR ADDR_DS_GP_RESIDENT
#define GP_RESIDENT_SIZE DS_GP_RESIDENT_SIZE
static uint8_t *volatile g_pending_img; static volatile uint32_t g_pending_sz;
static int g_boot_failed;

int gp_dsp_init(void) {   /* the program itself starts once the title downloads its effects image */
    if (!GP_RESIDENT_ADDR) return 0;   /* resident program address unknown: legacy fold-down mixer */
    if (g_gp.scratch) return 1;
    g_gp.scratch = (uint8_t *)VirtualAlloc(NULL, GP_SCRATCH_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    return g_gp.scratch != NULL;
}
/* DownloadEffectsImage (title thread): decrypt now, the mixer thread boots with it */
void gp_dsp_load_image(const void *img, uint32_t sz) {
    uint8_t *d = decrypt_image((const uint8_t *)img, sz);
    if (!d) { GLOG("gp: effects image not recognised (size %u)", sz); return; }
    uint32_t h = 2166136261u; for (uint32_t i = 0; i < sz; i++) { h ^= d[i]; h *= 16777619u; }
    GLOG("gp: effects image %u bytes decrypted (fnv %08x)", sz, h);
    g_pending_sz = sz;
    uint8_t *old = (uint8_t *)InterlockedExchangePointer((void *volatile *)&g_pending_img, d);
    free(old);
}

/* Boot exactly like DSound: GPRST releases the boot ROM (scratch[0..0x2000] -> P), the resident program
 * initialises, then DownloadEffectsImage puts the image at scratch+0x800 and posts command 3 at +0x810. */
static int gp_boot(const uint8_t *img, uint32_t sz) {
    uint8_t *scr = g_gp.scratch;
    memset(&g_gp, 0, sizeof g_gp); g_gp.scratch = scr;
    memset(scr, 0, GP_SCRATCH_SIZE);
    dsp_core_t *c = &g_gp.core;
    c->is_gp = true;
    c->read_peripheral = gp_read_periph;
    c->write_peripheral = gp_write_periph;
    g_gp.dma.mem_read = gp_dma_mem_read; g_gp.dma.mem_write = gp_dma_mem_write;
    g_gp.dma.scratch_rw = gp_scratch_rw; g_gp.dma.fifo_rw = gp_fifo_rw;
    memset(c->pram, 0xCA, sizeof c->pram); memset(c->xram, 0xCA, sizeof c->xram); memset(c->yram, 0xCA, sizeof c->yram);  /* power-on contents, as the reference */
    dsp56k_reset_cpu(c);
    memcpy(scr, (const void *)(uintptr_t)GP_RESIDENT_ADDR, GP_RESIDENT_SIZE);  /* resident program, from the title's DSound */
    memcpy(c->pram, scr, 0x800 * 4);                                           /* boot ROM: scratch -> P */
    for (int i = 0; i < 0x800; i++) c->pram[i] &= 0x00ffffff;
    memset(c->pram_opcache, 0, sizeof c->pram_opcache);
    gp_translate();
    for (int i = 0; i < 4; i++) gp_frame();
    memcpy(scr + 0x800, img + 0x800, 0x10);                                    /* header (command word at 0x810 stays 0) */
    memcpy(scr + 0x814, img + 0x814, sz - 0x814);                              /* rest of the header + decrypted body */
    *(uint32_t *)(scr + 0x810) = 3;
    int f;
    for (f = 0; f < 200 && *(uint32_t *)(scr + 0x810); f++) gp_frame();
    g_gp.ready = *(uint32_t *)(scr + 0x810) == 0;
    if (g_gp.ready) gp_translate();
    GLOG("gp: native DSP program %s (effects image acknowledged after %d frames)", g_gp.ready ? "running" : "FAILED", f);
    return g_gp.ready;
}

/* One 32-sample frame: in = 32 mixbins x 32 samples (float, +-1), out = stereo interleaved 32 frames. */
static inline uint32_t f_to_24(float x) {
    int32_t v = (int32_t)lrintf(x * 8388608.0f);
    if (v > 0x7FFFFF) v = 0x7FFFFF; if (v < -0x800000) v = -0x800000;
    return (uint32_t)v & 0xFFFFFF;
}
static inline float s24_to_f(uint32_t v) { return (float)((int32_t)(v << 8) >> 8) / 8388608.0f; }
static void gp_apply_pending(void);
void gp_dsp_selftest(int frames);
static uint32_t g_i3dl2_early[12]; static volatile LONG g_i3dl2_have_early;   /* a room set before the boot */
int gp_dsp_frame(const float in[32][32], float *out_lr) {
    if (!g_gp.ready) {   /* boot here, on the mixer thread, once the title has handed over its effects image */
        if (!g_pending_img || g_boot_failed || !g_gp.scratch) return 0;
        uint8_t *img = (uint8_t *)InterlockedExchangePointer((void *volatile *)&g_pending_img, NULL);
        if (!img) return 0;
        int ok = gp_boot(img, g_pending_sz); free(img);
        if (!ok) { g_boot_failed = 1; return 0; }
        { extern void gp_dsp_set_i3dl2(const void *); static uint32_t l[12]; if (g_i3dl2_have_early) { memcpy(l, g_i3dl2_early, sizeof l); gp_dsp_set_i3dl2(l); } }
        { extern int ini_int(const wchar_t *, const wchar_t *, int); int st = ini_int(L"debug", L"gp_selftest", 0); if (st) gp_dsp_selftest(st); }
    }
    gp_apply_pending();
    /* debug [debug] gp_impulse=B+1: after 60 s, silence the input for 1 s with one impulse in mixbin B and log
     * when/where it comes out of the speaker rings (finds delays/echoes in the effects chain) */
    static int imp = -2; static unsigned imp_f; if (imp == -2) { extern int ini_int(const wchar_t *, const wchar_t *, int); imp = ini_int(L"debug", L"gp_impulse", 0) - 1; }
    static unsigned tick; tick++;
    int testing = imp >= 0 && tick >= 90000 && tick < 90000 + 1500;
    for (int b = 0; b < 32; b++) for (int i = 0; i < 32; i++) g_gp.core.mixbuffer[b * 32 + i] = testing ? 0 : f_to_24(in[b][i]);
    if (testing && tick == 90000) g_gp.core.mixbuffer[imp * 32] = f_to_24(0.5f);
    static unsigned cnt; static double ein, eout, ebin[32], ech[6];
    for (int b = 0; b < 32; b++) for (int i = 0; i < 32; i++) { ein += (double)in[b][i] * in[b][i]; ebin[b] += (double)in[b][i] * in[b][i]; }
    int r = gp_frame();
    if (r < 0) { static int n; if (n++ < 5) GLOG("gp: frame did not finish (budget)"); }
    /* The resident program DMAs the six speaker channels (mixbins 0-5 after the effects chain) into circular
     * scratch buffers through the descriptors at X:$25.. (stride 7): FL $8000, C $8800, FR $9000, BL $9800,
     * BR $A000, LFE $A800, 512 x 24-bit each; X:desc+4 is the write-back offset just past this frame. */
    float ch[6][32];
    for (int c = 0; c < 6; c++) {
        uint32_t d = 0x25 + c * 7;
        uint32_t base = g_gp.core.xram[d + 5], size = g_gp.core.xram[d + 6] + 1, off = g_gp.core.xram[d + 4];
        uint32_t start = (off + size - 32 * 4) % size;
        for (int i = 0; i < 32; i++) {
            uint32_t a = base + (start + i * 4) % size;
            ch[c][i] = a + 4 <= GP_SCRATCH_SIZE ? s24_to_f(*(const uint32_t *)(g_gp.scratch + a)) : 0.f;
        }
    }
    if (testing) { static int nl; float mx[6] = { 0 }; for (int c = 0; c < 6; c++) for (int i = 0; i < 32; i++) if (fabsf(ch[c][i]) > mx[c]) mx[c] = fabsf(ch[c][i]);
        if ((mx[0] > 1e-3f || mx[1] > 1e-3f || mx[2] > 1e-3f || mx[3] > 1e-3f || mx[4] > 1e-3f || mx[5] > 1e-3f) && nl++ < 60)
            GLOG("gp impulse bin %d: +%u ms  FL %.3f C %.3f FR %.3f BL %.3f BR %.3f LFE %.3f", imp, (tick - 90000) * 2 / 3, mx[0], mx[1], mx[2], mx[3], mx[4], mx[5]); }
    /* channel order of the descriptors: FL, C, FR, BL, BR, LFE; stereo fold-down (ITU, LFE omitted) */
    for (int i = 0; i < 32; i++) {
        out_lr[i * 2]     = ch[0][i] + 0.7071f * ch[1][i] + 0.7071f * ch[3][i];
        out_lr[i * 2 + 1] = ch[2][i] + 0.7071f * ch[1][i] + 0.7071f * ch[4][i];
    }
    for (int i = 0; i < 32; i++) { float x = out_lr[i * 2]; eout += (double)x * x; for (int c = 0; c < 6; c++) ech[c] += (double)ch[c][i] * ch[c][i]; }
    if (++cnt % 6000 == 0) {
        extern int g_verbose;
        if (g_verbose) GLOG("gp: 4 s energy in %.3g out %.3g (r=%d)", ein, eout, r);
        if (g_verbose) { char b1[400]; int k = 0; for (int b = 0; b < 12; b++) k += sprintf(b1 + k, " %d:%.2g", b, ebin[b]); GLOG("gp:   bins%s", b1); k = 0; for (int c = 0; c < 6; c++) k += sprintf(b1 + k, " %d:%.2g", c, ech[c]); GLOG("gp:   rings%s", b1); }
        memset(ebin, 0, sizeof ebin); memset(ech, 0, sizeof ech);
        ein = eout = 0;
    }

    return 1;
}
/* host access to GP memory (DSound writes effect parameters through the 0xFE83xxxx window) */
void gp_dsp_write_x(uint32_t addr, uint32_t v) { if (addr < DSP_XRAM_SIZE) g_gp.core.xram[addr] = v & 0xFFFFFF; }
uint32_t gp_dsp_read_x(uint32_t addr) { return addr < DSP_XRAM_SIZE ? g_gp.core.xram[addr] : 0; }

/* [debug] gp_selftest=N: feed the same noise as tools/dsp/ref/dspref.exe and log the same checksums */
void gp_dsp_selftest(int frames) {   /* runs right after the boot: same post-load state as the reference */
    if (!g_gp.ready) return;
    uint32_t rng = 12345, h = 2166136261u;
    LARGE_INTEGER t0, t1, f; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    for (int n = 0; n < frames; n++) {
        for (int b = 0; b < 32; b++) for (int i = 0; i < 32; i++) {
            rng = rng * 1103515245 + 12345;
            int32_t v = (int32_t)(rng >> 8) >> 3;
            g_gp.core.mixbuffer[b * 32 + i] = (uint32_t)v & 0xFFFFFF;
        }
        gp_frame();
        for (int k = 0; k < 1024; k++) { h ^= g_gp.core.mixbuffer[k]; h *= 16777619u; }
        for (int k = 0; k < 4096; k++) { h ^= g_gp.core.xram[k]; h *= 16777619u; }
        if (n == 9 || n == 99 || n == frames - 1) GLOG("gp selftest: checksum after %d frames: %08x", n + 1, h);
    }
    QueryPerformanceCounter(&t1);
    {   /* same input through the float API: noise in mixbins 0/1 only, report the stereo output level */
        static float in[32][32]; float out[64]; double e = 0, ei = 0;
        for (int n = 0; n < 60; n++) {
            memset(in, 0, sizeof in);
            for (int b = 0; b < 2; b++) for (int i = 0; i < 32; i++) { rng = rng * 1103515245 + 12345; in[b][i] = (float)((int32_t)(rng >> 8) >> 3) / 8388608.0f; ei += in[b][i] * in[b][i]; }
            gp_dsp_frame(in, out);
            for (int i = 0; i < 64; i++) e += out[i] * out[i];
        }
        GLOG("gp selftest: float API, noise in bins 0/1: in %.1f dB, out %.1f dB", 10 * log10(ei / (60 * 64) + 1e-30), 10 * log10(e / (60 * 64) + 1e-30));
    }
    GLOG("gp selftest: %d frames in %.1f ms (%.1f%% of real time), %u steps outside P memory", frames,
         (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart, (t1.QuadPart - t0.QuadPart) * 100.0 / f.QuadPart / (frames * 32.0 / 48000.0), g_gp.fallback_count);
}

/* ---- I3DL2 listener -> reverb effect parameters ----
 * As DSound's commit (0x1CA09A): read the reverb's first 0x118 state bytes (effect 0 = I3DL2 per the image's
 * DSEFFECTIMAGELOC, state at X:$80), run DSound's own conversion (0x1C6AD8: listener, buffer), set bit 2 of
 * state word 4 and store state bytes 0x10..0x13 and 0x118..0x21F. DSound moves them with loader command 2
 * between frames; here they are applied to X memory right before the next frame. */
#define I3DL2_STATE_X 0x80
static volatile LONG g_i3dl2_pending;
static uint32_t g_i3dl2_w4, g_i3dl2_blk[0x108 / 4];
void gp_dsp_set_i3dl2(const void *listener) {
    if (!listener || !ADDR_DS_I3DL2_CONVERT) return;
    if (!g_gp.ready) { memcpy(g_i3dl2_early, listener, sizeof g_i3dl2_early); g_i3dl2_have_early = 1; return; }   /* applied after the boot */
    uint32_t buf[0x240 / 4] = { 0 };
    for (int k = 0; k < 0x118 / 4; k++) buf[k] = g_gp.core.xram[I3DL2_STATE_X + k];
    uint32_t L[16] = { 0 };
    L[0] = 0xFFF;                                         /* all listener parameters changed */
    memcpy(&L[1], listener, 12 * 4);
    ((void (__stdcall *)(void *, void *))ADDR_DS_I3DL2_CONVERT)(L, buf);
    buf[0x10 / 4] |= 4;
    g_i3dl2_w4 = buf[0x10 / 4];
    memcpy(g_i3dl2_blk, (uint8_t *)buf + 0x118, sizeof g_i3dl2_blk);
    InterlockedExchange(&g_i3dl2_pending, 1);
}
static void gp_apply_pending(void) {
    if (!InterlockedExchange(&g_i3dl2_pending, 0)) return;
    g_gp.core.xram[I3DL2_STATE_X + 0x10 / 4] = g_i3dl2_w4 & 0xFFFFFF;
    for (int k = 0; k < 0x108 / 4; k++) g_gp.core.xram[I3DL2_STATE_X + 0x118 / 4 + k] = g_i3dl2_blk[k] & 0xFFFFFF;
}
