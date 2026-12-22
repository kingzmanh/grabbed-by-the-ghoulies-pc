/* Library replacement: each XDK library entry point found by the symbol scan (gen_tables.h) is
 * overwritten with a JMP to its PC implementation. Entry points without an implementation get a
 * trap that names the function, so missing pieces show up immediately. */
#include "common.h"
#ifdef DEMOS_RUNTIME
#include "gen_tables_demos.h"
#else
#include "gen_tables.h"
#endif

const HookImpl *xapi_hooks(int *n);
const HookImpl *d3d_hooks(int *n);
const HookImpl *dsound_hooks(int *n);

void patch_bytes(uint32_t at, const void *bytes, size_t n) { memcpy(XBOX_PTR(at), bytes, n); }
void patch_jmp(uint32_t at, void *target) {
    uint8_t *p = (uint8_t *)XBOX_PTR(at);
    p[0] = 0xE9; *(int32_t *)(p + 1) = (int32_t)((uintptr_t)target - (at + 5));
}

typedef struct { uint32_t addr; const char *lib, *name, *cc; unsigned stack; } HookSym;
static const HookSym g_extra[] = {
    { ADDR_XAPI_MOUNT_UTILITY, "XAPILIB", "XMountUtilityDrive", "stdcall", 4 },
    { ADDR_XAPI_FORMAT_UTILITY, "XAPILIB", "XFormatUtilityDrive", "stdcall", 0 },
    { ADDR_XAPI_VERIFY_MEDIA, "XAPILIB", "XapiVerifyMediaInDrive", "stdcall", 0 },
};
static const HookSym *g_all[512]; static int g_nall;

static void __stdcall hook_trap(uint32_t idx) {
    const HookSym *s = g_all[idx];
    fatal("Unimplemented XDK function %s::%s (%s, %u arg bytes) @%08X", s->lib, s->name, s->cc, s->stack, s->addr);
}

void dsound_patch_title(void);
/* gen_tables g_rdtsc_sites: titles time themselves with the raw TSC at the Xbox's 733.33 MHz. Each rdtsc (plus the
 * instructions after it, >= 5 bytes) becomes a jmp to a trampoline: pushfd/push ecx/call xbox_tsc/pop ecx/popfd,
 * the displaced instructions (a call/jmp rel32 among them relocated), jmp back. */
uint64_t xbox_tsc(void); void xbox_tsc_init(void);
static void patch_rdtsc_sites(void) {
#ifdef HAVE_RDTSC_SITES
    xbox_tsc_init();
    size_t ns = sizeof(g_rdtsc_sites) / sizeof(g_rdtsc_sites[0]);
    uint8_t *p = (uint8_t *)VirtualAlloc(NULL, ns * 48 + 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    int n = 0;
    for (size_t i = 0; i < ns; i++) {
        uint32_t a = g_rdtsc_sites[i].addr, len = g_rdtsc_sites[i].len, rel = g_rdtsc_sites[i].rel;
        if (!a) continue;
        uint8_t *src = (uint8_t *)XBOX_PTR(a);
        if (src[0] != 0x0F || src[1] != 0x31) { LOG("rdtsc site %08X mismatch (%02X %02X): gen_tables.h is from another XBE", a, src[0], src[1]); continue; }
        uint8_t *t = p;
        *p++ = 0x9C; *p++ = 0x51;                                                     /* pushfd; push ecx */
        *p++ = 0xE8; *(int32_t *)p = (int32_t)((uint8_t *)xbox_tsc - (p + 4)); p += 4; /* call xbox_tsc -> edx:eax */
        *p++ = 0x59; *p++ = 0x9D;                                                     /* pop ecx; popfd */
        memcpy(p, src + 2, len - 2);
        if (rel != 0xFF) { uint32_t tgt = a + rel + 5 + *(int32_t *)(src + rel + 1); *(int32_t *)(p + rel - 2 + 1) = (int32_t)(tgt - (uint32_t)(uintptr_t)(p + rel - 2 + 5)); }
        p += len - 2;
        *p++ = 0xE9; *(int32_t *)p = (int32_t)(a + len - (uint32_t)(uintptr_t)(p + 4)); p += 4;
        uint8_t j[16]; j[0] = 0xE9; *(int32_t *)(j + 1) = (int32_t)((uint32_t)(uintptr_t)t - (a + 5));
        for (uint32_t k = 5; k < len; k++) j[k] = 0x90;
        patch_bytes(a, j, len);
        n++;
    }
    LOG("rdtsc: %d sites now read the Xbox-rate TSC", n);
#endif
}
void hooks_install(void) {
    dsound_patch_title();
    frame_rate_patch_title();
    patch_rdtsc_sites();
    const HookImpl *tabs[3]; int ns[3];
    tabs[0] = xapi_hooks(&ns[0]); tabs[1] = d3d_hooks(&ns[1]); tabs[2] = dsound_hooks(&ns[2]);
    for (size_t i = 0; i < sizeof(g_hook_syms) / sizeof(g_hook_syms[0]); i++) if (g_hook_syms[i].addr) g_all[g_nall++] = (const HookSym *)&g_hook_syms[i];
    for (size_t i = 0; i < sizeof(g_extra) / sizeof(g_extra[0]); i++) if (g_extra[i].addr) g_all[g_nall++] = &g_extra[i];   /* 0 = not in this XBE */
    uint8_t *traps = (uint8_t *)VirtualAlloc(NULL, 0x4000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    int impl = 0, trap = 0;
    for (int i = 0; i < g_nall; i++) {
        const HookSym *s = g_all[i]; void *fn = NULL;
        for (int t = 0; t < 3 && !fn; t++) for (int k = 0; k < ns[t]; k++) if (!strcmp(tabs[t][k].name, s->name)) { fn = tabs[t][k].fn; break; }
        if (fn) impl++;
        else {
            uint8_t *st = traps + i * 16;
            st[0] = 0x68; *(uint32_t *)(st + 1) = (uint32_t)i;
            st[5] = 0xE8; *(int32_t *)(st + 6) = (int32_t)((uintptr_t)hook_trap - ((uintptr_t)st + 10));
            fn = st; trap++;
        }
        patch_jmp(s->addr, fn);
    }
    LOG("hooks: %d implemented, %d traps", impl, trap);
}
