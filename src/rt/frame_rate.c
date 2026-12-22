/* 60 fps support.
 *
 * The title measures every frame in vertical blanks and scales its movement by that time, so running it at
 * presentation interval 1 instead of 2 mostly just works. A few places do a fixed amount of work per frame.
 * They are patched here to use the share of a 1/30 s frame that the current frame stands for (g_share):
 * always 1 with the frame rate at 30, and 0.5 for each 1/60 s frame at 60. */
#include "common.h"
#include <math.h>

#ifdef DEMOS_RUNTIME   /* the demos program runs at its own rate */
void frame_rate_advance(uint32_t vblanks) {}
void frame_rate_patch_title(void) {}
#else
static volatile LONG g_tick_new = 1;    /* this frame starts a new 1/30 s tick */
static volatile LONG g_tick_count;      /* number of ticks so far */
static float g_share = 1.0f;
static volatile LONG g_by_ticks;        /* 60 fps is on */
static int g_log_time;

/* the per-frame amounts, at g_share = 1 exactly the title's own values */
static float g_water_step, g_smash_clamp, g_smash_rest, g_cloth_clamp, g_scroll_step, g_spin_decay, g_lamp_chance;
static float g_verlet_scale = 1.0f;     /* the last movement was made over a frame of another length: rescale it */
static const float g_zero = 0.0f;

static const struct { uint32_t operand, original; float *value; } g_operands[] = {
    { ADDR_FPS_WATER_STEP,  0x0032B124, &g_water_step },
    { ADDR_FPS_SMASH_CLAMP, 0x0032B150, &g_smash_clamp },
    { ADDR_FPS_SMASH_REST,  0x0032B568, &g_smash_rest },
    { ADDR_FPS_CLOTH_CLAMP, 0x0032B150, &g_cloth_clamp },
    { ADDR_FPS_SCROLL_STEP, 0x0032B314, &g_scroll_step },
    { ADDR_FPS_SPIN_DECAY,  0x0032B670, &g_spin_decay },
    { ADDR_FPS_LAMP_CHANCE, 0x0032B124, &g_lamp_chance },
};
#define NOPERANDS (sizeof(g_operands) / sizeof(g_operands[0]))
static float g_original[NOPERANDS];

static void set_share(float share) {
    g_verlet_scale = share / g_share;
    g_share = share;
    for (size_t i = 0; i < NOPERANDS; i++) {
        float v = g_original[i];
        if (g_operands[i].value == &g_spin_decay) v = share == 1.0f ? v : sqrtf(v);          /* a factor per frame */
        else if (g_operands[i].value == &g_smash_rest) v *= share * share;                   /* a squared distance */
        else v *= share;
        *g_operands[i].value = v;
    }
}

/* called by Swap with the number of 60 Hz vertical blanks the frame took */
void frame_rate_advance(uint32_t vblanks) {
    static uint32_t acc;
    g_by_ticks = g_cfg.fps60;
    if (!g_by_ticks) { acc = 0; g_tick_new = 1; g_tick_count++; }
    else {
        acc += vblanks;
        g_tick_new = acc >= 2;
        if (g_tick_new) { g_tick_count++; acc = acc > 2 ? 1 : 0; }
    }
    set_share(g_by_ticks && vblanks < 2 ? 0.5f : 1.0f);
    if (g_log_time) {
        static LARGE_INTEGER f, t0; static uint32_t n, hist[6], ticks0; static float game0;
        LARGE_INTEGER t; QueryPerformanceCounter(&t);
        if (!f.QuadPart) { QueryPerformanceFrequency(&f); t0 = t; }
        n++; hist[vblanks > 5 ? 5 : vblanks]++;
        double el = (double)(t.QuadPart - t0.QuadPart) / f.QuadPart;
        if (el >= 5.0) {
            float game = *(float *)XBOX_PTR(ADDR_GAME_TIME);
            LOG("TIME %.2f s: %.1f fps, game clock +%.2f s, ticks %u, vblanks/frame 1:%u 2:%u 3:%u 4:%u 5+:%u", el, n / el, game - game0,
                (uint32_t)g_tick_count - ticks0, hist[1], hist[2], hist[3], hist[4], hist[5]);
            game0 = game; ticks0 = (uint32_t)g_tick_count; n = 0; memset(hist, 0, sizeof(hist)); t0 = t;
        }
    }
}

/* Light flicker: "test [frame counter], eax / jne skip" picks a new brightness every few frames.
 * Count ticks instead, and skip the frames that do not start one. */
static __declspec(naked) void flicker_test(void) {
    __asm {
        cmp g_by_ticks, 0
        je by_frames
        cmp g_tick_new, 0
        je between
        test g_tick_count, eax
        ret
    by_frames:
        push ecx
        mov ecx, ADDR_FRAME_COUNT
        test dword ptr [ecx], eax
        pop ecx
        ret
    between:
        test esp, esp           /* not zero: the title's jne skips */
        ret
    }
}

/* Cloth and pieces: xmm0 = 1 - damping is the share of the last frame's movement that carries on. */
static __declspec(naked) void verlet_damp(void) {
    __asm {
        subss xmm0, dword ptr [esi + 0x1C]
        cmp dword ptr g_share, 0x3F800000
        je done
        comiss xmm0, g_zero
        jbe done
        sqrtss xmm0, xmm0
    done:
        mulss xmm0, g_verlet_scale
        ret
    }
}

static __declspec(naked) void cloth_ties(void) {
    __asm {
        cmp g_tick_new, 0
        je skip
        push ADDR_FPS_CLOTH_TIES
    skip:
        ret
    }
}

static int bytes_are(uint32_t at, const char *want, size_t n) { return !memcmp(XBOX_PTR(at), want, n); }

static void patch_call(uint32_t at, void *target, size_t n) {
    uint8_t b[8]; memset(b, 0x90, sizeof(b));
    b[0] = 0xE8; *(int32_t *)(b + 1) = (int32_t)((uintptr_t)target - (at + 5));
    patch_bytes(at, b, n);
}

void frame_rate_patch_title(void) {
    g_log_time = ini_int(L"debug", L"log_time", 0);
    int ok = bytes_are(ADDR_FPS_FLICKER_A, "\x85\x05\x58\xEA\x4D\x00\x75", 7) && bytes_are(ADDR_FPS_FLICKER_B, "\x85\x05\x58\xEA\x4D\x00\x75", 7)
          && bytes_are(ADDR_FPS_VERLET_DAMP, "\xF3\x0F\x5C\x46\x1C", 5)
          && *(uint8_t *)XBOX_PTR(ADDR_FPS_CLOTH_TIES_CALL) == 0xE8
          && *(int32_t *)XBOX_PTR(ADDR_FPS_CLOTH_TIES_CALL + 1) == (int32_t)(ADDR_FPS_CLOTH_TIES - (ADDR_FPS_CLOTH_TIES_CALL + 5));
    for (size_t i = 0; i < NOPERANDS; i++) ok = ok && *(uint32_t *)XBOX_PTR(g_operands[i].operand) == g_operands[i].original;
    if (!ok) { LOG("frame rate: unexpected title code, 60 fps patches left out"); return; }
    for (size_t i = 0; i < NOPERANDS; i++) {
        uint32_t p = (uint32_t)(uintptr_t)g_operands[i].value;
        g_original[i] = *(float *)XBOX_PTR(g_operands[i].original);
        patch_bytes(g_operands[i].operand, &p, 4);
    }
    set_share(1.0f);
    patch_call(ADDR_FPS_FLICKER_A, flicker_test, 6);
    patch_call(ADDR_FPS_FLICKER_B, flicker_test, 6);
    patch_call(ADDR_FPS_VERLET_DAMP, verlet_damp, 5);
    patch_call(ADDR_FPS_CLOTH_TIES_CALL, cloth_ties, 5);
    LOG("frame rate: per-frame code patched");
}
#endif
