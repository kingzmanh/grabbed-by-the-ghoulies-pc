/* XBE loader: copy sections to their fixed VAs inside the stub-reserved range, keep a relocated
 * copy of the header (the PE header of the stub owns 0x10000) and patch the XAPI reads of it. */
#include "common.h"
#ifdef DEMOS_RUNTIME
#include "gen_tables_demos.h"
#else
#include "gen_tables.h"
#endif

XbeInfo g_xbe;
#define RD32(p, o) (*(uint32_t *)((uint8_t *)(p) + (o)))

int xbe_load(const wchar_t *path) {
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    DWORD sz = GetFileSize(f, NULL), got = 0;
    uint8_t *d = (uint8_t *)malloc(sz);
    ReadFile(f, d, sz, &got, NULL); CloseHandle(f);
    if (got != sz || memcmp(d, "XBEH", 4)) return 0;
    uint32_t base = RD32(d, 0x104);
    if (base != 0x10000) fatal("unexpected XBE base %08X", base);
    g_xbe.base = base;
    g_xbe.hdr_size = RD32(d, 0x108);
    g_xbe.img_size = RD32(d, 0x10C);
    uint32_t e = RD32(d, 0x128), k = RD32(d, 0x158);
    if (((e ^ 0xA8FC57ABu) - base) < g_xbe.img_size) { g_xbe.entry = e ^ 0xA8FC57ABu; g_xbe.kthunk = k ^ 0x5B6D40B6u; }
    else { g_xbe.entry = e ^ 0x94859D4Bu; g_xbe.kthunk = k ^ 0xEFB1F152u; }
    g_xbe.tls_dir = RD32(d, 0x12C);
    g_xbe.title_id = RD32(d, RD32(d, 0x118) - base + 8);
    LOG("XBE: entry=%08X kthunk=%08X img=%X hdr=%X title=%08X", g_xbe.entry, g_xbe.kthunk, g_xbe.img_size, g_xbe.hdr_size, g_xbe.title_id);

    uint32_t hsz = (RD32(d, 0x110) > g_xbe.hdr_size ? RD32(d, 0x110) : g_xbe.hdr_size);
    hsz = (hsz + 0xFFF) & ~0xFFFu;
    uint8_t *h = (uint8_t *)VirtualAlloc(NULL, hsz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    memcpy(h, d, g_xbe.hdr_size);
    g_xbe.hdr_copy = h; g_xbe.hdr_delta = (uint32_t)(uintptr_t)h - base;
#define RELOC(off) do { uint32_t v = RD32(h, off); if (v >= base && v < base + g_xbe.hdr_size) RD32(h, off) = v + g_xbe.hdr_delta; } while (0)
    uint32_t nsec = RD32(d, 0x11C), secoff = RD32(d, 0x120) - base;
    static const uint32_t hdr_ptrs[] = { 0x118, 0x120, 0x14C, 0x150, 0x154, 0x164, 0x168, 0x16C, 0x170 };
    for (int i = 0; i < (int)(sizeof(hdr_ptrs) / 4); i++) RELOC(hdr_ptrs[i]);
    for (uint32_t i = 0; i < nsec; i++) {
        uint32_t o = secoff + i * 56;
        RELOC(o + 20); RELOC(o + 28); RELOC(o + 32);
    }
    for (uint32_t i = 0; i < nsec; i++) {
        uint32_t o = secoff + i * 56;
        uint32_t va = RD32(d, o + 4), vs = RD32(d, o + 8), ra = RD32(d, o + 12), rs = RD32(d, o + 16);
        if (va < 0x11000 || va + vs > XBE_RANGE_END) fatal("section %u outside reserve: %08X+%X", i, va, vs);
        memset(XBOX_PTR(va), 0, vs);
        memcpy(XBOX_PTR(va), d + ra, rs < vs ? rs : vs);
        LOG("  section %-16s %08X %6X", (char *)(d + RD32(d, o + 20) - base), va, vs);
    }
    for (size_t i = 0; i < sizeof(g_hdr_sites) / sizeof(g_hdr_sites[0]); i++) {
        if (!g_hdr_sites[i].addr) continue;   /* empty table (not generated yet) */
        uint32_t *disp = (uint32_t *)XBOX_PTR(g_hdr_sites[i].addr + g_hdr_sites[i].disp_off);
        if (*disp != g_hdr_sites[i].value) fatal("hdr site %08X mismatch", g_hdr_sites[i].addr);
        *disp = g_hdr_sites[i].value + g_xbe.hdr_delta;
    }
    free(d);
    return 1;
}
