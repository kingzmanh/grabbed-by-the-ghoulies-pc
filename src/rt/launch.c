/* Switching between the two programs on the disc: the game (default.xbe) and its demos menu (cdx.xbe).
 * On the Xbox a title starts another one by filling the kernel's launch data page and rebooting into it. Here the
 * page is written to hdd\launch.dat, the exe is started again (with DEMOS_SWITCH for the demos program) and this
 * process ends. The window's place, size and fullscreen state travel along. */
#include "common.h"

#define RESUME_SWITCH L"-resume"
#define LAUNCH_MAGIC  0x314C4247u   /* "GBL1" */
typedef struct { uint32_t magic, has_window; WindowState window; uint8_t page[LAUNCH_PAGE_SIZE]; } LaunchFile;

static LaunchFile g_resume;

static void launch_path(wchar_t *p) { swprintf(p, MAX_PATH, L"%s\\launch.dat", g_save_dir); }

static int has_switch(const wchar_t *s) {
    const wchar_t *c = wcsstr(GetCommandLineW(), s);
    return c && (c[wcslen(s)] == 0 || c[wcslen(s)] == L' ');
}

/* at start: the data left by the program that started this one (NULL if started normally) */
const void *launch_resume_page(void) {
    wchar_t p[MAX_PATH]; launch_path(p);
    if (has_switch(RESUME_SWITCH)) {
        FILE *f = _wfopen(p, L"rb");
        if (f) {
            if (fread(&g_resume, 1, sizeof(g_resume), f) != sizeof(g_resume) || g_resume.magic != LAUNCH_MAGIC) memset(&g_resume, 0, sizeof(g_resume));
            fclose(f);
        }
    }
    DeleteFileW(p);
    if (!g_resume.magic) return NULL;
    LOG("launched by the other program, launch data type %lu", (unsigned long)*(uint32_t *)g_resume.page);
    return g_resume.page;
}
const WindowState *launch_resume_window(void) { return g_resume.magic && g_resume.has_window ? &g_resume.window : NULL; }

/* page: +0 launch data type, +4 title id, +8 path of the program ("\Device\CdRom0;cdx.xbe"), +400h launch data.
 * Returns if there is nothing to start (the title asked for the Xbox dashboard). */
void launch_other_title(const void *page) {
    char path[521]; memcpy(path, (const uint8_t *)page + 8, 520); path[520] = 0;
    LOG("launch request: '%s'", path);
    _strlwr(path);
    int demos = strstr(path, "cdx.xbe") != NULL;
    if (!demos && !strstr(path, "default.xbe")) return;

    static LaunchFile out;
    out.magic = LAUNCH_MAGIC;
    out.has_window = window_state_get(&out.window);
    memcpy(out.page, page, LAUNCH_PAGE_SIZE);
    wchar_t p[MAX_PATH]; launch_path(p);
    FILE *f = _wfopen(p, L"wb");
    if (!f) { LOG("launch: cannot write %ls", p); return; }
    fwrite(&out, 1, sizeof(out), f); fclose(f);

    wchar_t exe[MAX_PATH], cmd[MAX_PATH + 64];
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    swprintf(cmd, MAX_PATH + 64, L"\"%s\" %s" RESUME_SWITCH, exe, demos ? DEMOS_SWITCH L" " : L"");
    STARTUPINFOW si = { sizeof(si) }; PROCESS_INFORMATION pi;
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, g_exe_dir, &si, &pi)) { LOG("launch failed: %lu", GetLastError()); return; }
    AllowSetForegroundWindow(pi.dwProcessId);
    WaitForInputIdle(pi.hProcess, 8000);   /* until its window is up, so the desktop does not show in between */
}
