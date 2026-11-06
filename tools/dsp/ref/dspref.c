#include <math.h>
/* Offline reference tool for the GP DSP program (development only, not part of the port).
 * Loads Microsoft's resident GP program + the title's decrypted effects image the way DSound does,
 * runs frames on the xemu DSP56300 interpreter, and dumps P/X/Y memory and a disassembly.
 * usage: dspref <gp_resident.bin> <image_decrypted.bin> <outdir> [frames] */
#include "qemu/osdep.h"
#include "dsp.h"
#include "interp/dsp_cpu.h"
int dsp56k_disasm_at(dsp_core_t* dsp, uint32_t pc, char *out, size_t outlen);

unsigned char g_cov[4096];
int g_dma_log;
unsigned g_tr[300000], g_trn;
static uint32_t g_scr_max, g_scr_min = 0xFFFFFFFF;
int dsp56k_np_index(uint32_t op);
static uint8_t *g_scratch;            /* GP scratch space (identity SGE) */
static uint32_t g_fifo_bytes[4];
static void scratch_rw(void *o, uint8_t *ptr, uint32_t addr, size_t len, bool dir) {
    if (addr + len > (16u << 20)) { fprintf(stderr, "scratch oob %x+%zx\n", addr, len); return; }
    if (addr >= 0x2000 && addr + len > g_scr_max) g_scr_max = addr + (uint32_t)len;
    if (addr >= 0x2000 && addr < g_scr_min) g_scr_min = addr;
    if (dir) memcpy(g_scratch + addr, ptr, len); else memcpy(ptr, g_scratch + addr, len);
}
static void fifo_rw(void *o, uint8_t *ptr, unsigned idx, size_t len, bool dir) {
    if (dir && idx < 4) g_fifo_bytes[idx] += (uint32_t)len;
    if (!dir) memset(ptr, 0, len);
}
static long fsize(FILE *f) { fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET); return n; }
static int g_feed; static int g_feed_mask = -1;
static uint32_t rng = 12345;
static int g_feed_delay;
static void feed_mixbins(DSPState *gp) {
    if (g_feed_delay > 0) { g_feed_delay--; for (int b = 0; b < 32; b++) for (int i = 0; i < 32; i++) dsp_write_memory(gp, 'X', 0x1400 + b * 32 + i, 0); return; }
    for (int b = 0; b < 32; b++) for (int i = 0; i < 32; i++) {
        rng = rng * 1103515245 + 12345;
        int32_t v = (int32_t)(rng >> 8) >> 3;          /* noise at about -18 dBFS */
        dsp_write_memory(gp, 'X', 0x1400 + b * 32 + i, ((g_feed_mask >> b) & 1) ? ((uint32_t)v & 0xFFFFFF) : 0);
    }
}
static int run_frame(DSPState *gp, int max_cycles) {
    if (g_feed) feed_mixbins(gp);
    dsp_start_frame(gp);
    dsp_set_halt_requested(gp, false);
    dsp_set_cycle_count(gp, 0);
    int c = 0;
    do { dsp_run(gp, 1000); c += 1000; } while (!dsp_get_halt_requested(gp) && c < max_cycles);
    return dsp_get_cycle_count(gp);
}
static void dump(DSPState *gp, const char *dir, const char *tag) {
    char p[512]; const char sp[3] = { 'P', 'X', 'Y' }; const int n[3] = { 4096, 4096, 2048 };
    for (int s = 0; s < 3; s++) {
        snprintf(p, sizeof p, "%s/%s_%c.bin", dir, tag, sp[s]);
        FILE *f = fopen(p, "wb");
        for (int i = 0; i < n[s]; i++) { uint32_t v = dsp_read_memory(gp, sp[s], i); fwrite(&v, 4, 1, f); }
        fclose(f);
    }
}
int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage\n"); return 1; }
    int frames = argc > 4 ? atoi(argv[4]) : 64;
    if (argc > 5) g_feed_mask = (int)strtoul(argv[5], NULL, 16);
    if (argc > 6) g_feed_delay = atoi(argv[6]);
    setvbuf(stdout, NULL, _IONBF, 0);
    g_scratch = calloc(1, 16u << 20);
    FILE *f = fopen(argv[1], "rb"); long rn = fsize(f); fread(g_scratch, 1, rn, f); fclose(f);
    f = fopen(argv[2], "rb"); long in = fsize(f); uint8_t *img = malloc(in); fread(img, 1, in, f); fclose(f);
    DSPState *gp = dsp_init(NULL, scratch_rw, fifo_rw, true);
    dsp_bootstrap(gp);                                   /* GPRST=3: boot ROM DMAs scratch[0..0x2000] to P */
    int cyc = 0;
    for (int i = 0; i < 4; i++) cyc = run_frame(gp, 2000000);
    printf("resident: 4 frames, last %d cycles, pc=%06x\n", cyc, ((dsp_core_t *)gp->backend)->pc);
    dump(gp, argv[3], "resident");
    /* DownloadEffectsImage (0x1C98E6/0x1C9679): header dwords at 0x800.., body at 0x818, then command 3 at 0x810 */
    memset(g_scratch + 0x800, 0, 24);
    memcpy(g_scratch + 0x800, img + 0x800, 16); memcpy(g_scratch + 0x814, img + 0x814, 4);
    memcpy(g_scratch + 0x818, img + 0x818, in - 0x818);
    *(uint32_t *)(g_scratch + 0x810) = 3;
    int f2;
    for (f2 = 0; f2 < 200 && *(uint32_t *)(g_scratch + 0x810); f2++) cyc = run_frame(gp, 4000000);
    printf("effects load: %d frames until ack (cmd=%u), last %d cycles\n", f2, *(uint32_t *)(g_scratch + 0x810), cyc);
    dump(gp, argv[3], "postload");
    { char tp[512]; snprintf(tp, sizeof tp, "%s/trace_ref.bin", argv[3]); FILE *tf = fopen(tp, "wb"); fwrite(g_tr, 4, g_trn, tf); fclose(tf); }
    { char sp[512]; snprintf(sp, sizeof sp, "%s/postload_scratch.bin", argv[3]); FILE *sf = fopen(sp, "wb"); fwrite(g_scratch, 1, 0x80000, sf); fclose(sf); }
    g_feed = 1;
    uint32_t h = 2166136261u;
    for (int i = 0; i < frames; i++) {
        if (i == 5) g_dma_log = 60;
        cyc = run_frame(gp, 4000000);
        if (i == 5) g_dma_log = 0;
        dsp_core_t *cc = (dsp_core_t *)gp->backend;
        for (int k = 0; k < 1024; k++) { h ^= cc->mixbuffer[k]; h *= 16777619u; }
        for (int k = 0; k < 4096; k++) { h ^= cc->xram[k]; h *= 16777619u; }
        if (i == 0) { char mp[512]; snprintf(mp, sizeof mp, "%s/f1_mem.bin", argv[3]); FILE *mf = fopen(mp, "wb"); fwrite(cc->xram, 4, 4096, mf); fwrite(cc->yram, 4, 2048, mf); fwrite(cc->mixbuffer, 4, 1024, mf); fwrite(g_scratch, 1, 0x80000, mf); fclose(mf); }
        if (i == frames - 1) { printf("ring rms:"); for (int c = 0; c < 6; c++) { double e = 0; uint32_t base = 0x8000 + c * 0x800; for (int k = 0; k < 512; k++) { int32_t x = (int32_t)(*(uint32_t *)(g_scratch + base + k * 4) << 8) >> 8; e += (double)x * x; } printf(" %d:%.0f", c, e > 0 ? 10 * log10(e / 512 / (8388608.0 * 8388608.0)) : -999); } puts(""); }
        if (i == frames - 1) { printf("mixbin rms after last frame:"); for (int b = 0; b < 32; b++) { double e = 0; for (int k = 0; k < 32; k++) { int32_t x = (int32_t)(cc->mixbuffer[b*32+k] << 8) >> 8; e += (double)x * x; } printf(" %d:%.0f", b, e > 0 ? 10*log10(e/32/(8388608.0*8388608.0)) : -999); } printf("\n"); }
        if (i == 9 || i == 99 || i == frames - 1) printf("checksum after %d frames: %08x\n", i + 1, h);
    }
    { char tp[512]; snprintf(tp, sizeof tp, "%s/trace_ref_all.bin", argv[3]); FILE *tf = fopen(tp, "wb"); fwrite(g_tr, 4, g_trn, tf); fclose(tf); }
    printf("scratch DMA range above boot area: %x .. %x\n", g_scr_min, g_scr_max);
    printf("after %d frames: %d cycles/frame, fifo bytes %u %u %u %u\n", frames, cyc, g_fifo_bytes[0], g_fifo_bytes[1], g_fifo_bytes[2], g_fifo_bytes[3]);
    dump(gp, argv[3], "loaded");
    char path[512]; snprintf(path, sizeof path, "%s/loaded_P.asm", argv[3]);
    FILE *o = fopen(path, "w");
    dsp_core_t *core = (dsp_core_t *)gp->backend;
    for (uint32_t pc = 0; pc < 4096;) {
        char s[256]; uint32_t w = dsp_read_memory(gp, 'P', pc);
        int len = dsp56k_disasm_at(core, pc, s, sizeof s);
        fprintf(o, "p:%04x  %06x%s %c %s\n", pc, w, len > 1 ? "+" : " ", g_cov[pc] ? '*' : ' ', s);
        pc += len;
    }
    fclose(o);
    /* instruction table for the C generator: pc word len np_index executed */
    snprintf(path, sizeof path, "%s/insts.csv", argv[3]);
    o = fopen(path, "w");
    for (uint32_t pc = 0; pc < 4096;) {
        char s[256]; uint32_t w = dsp_read_memory(gp, 'P', pc);
        int len = dsp56k_disasm_at(core, pc, s, sizeof s);
        fprintf(o, "%u,%u,%d,%d,%d\n", pc, w, len, dsp56k_np_index(w), g_cov[pc]);
        pc += len;
    }
    fclose(o);
    return 0;
}
