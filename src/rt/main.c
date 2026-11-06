/* Runtime entry: locate disc, load XBE into the reserved range, install the kernel and library
 * replacements, then run the title's own x86 entry point natively. */
#include "common.h"
#include <shlwapi.h>

wchar_t g_disc_dir[MAX_PATH], g_save_dir[MAX_PATH], g_exe_dir[MAX_PATH];
void window_init(void); void window_message_loop(void);

int ini_int(const wchar_t *section, const wchar_t *key, int def) {
    wchar_t ini[MAX_PATH]; swprintf(ini, MAX_PATH, L"%s\\" GAME_INI, g_exe_dir);
    return (int)GetPrivateProfileIntW(section, key, def, ini);
}

static LONG CALLBACK crash_handler(EXCEPTION_POINTERS *ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_ILLEGAL_INSTRUCTION || code == EXCEPTION_PRIV_INSTRUCTION ||
        code == EXCEPTION_INT_DIVIDE_BY_ZERO || code == EXCEPTION_STACK_OVERFLOW || code == EXCEPTION_BREAKPOINT) {
        CONTEXT *c = ep->ContextRecord;
        LOG("EXCEPTION %08lX at eip=%08lX (%s %08lX) eax=%08lX ebx=%08lX ecx=%08lX edx=%08lX esi=%08lX edi=%08lX ebp=%08lX esp=%08lX",
            code, c->Eip,
            ep->ExceptionRecord->NumberParameters > 1 ? (ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read") : "-",
            ep->ExceptionRecord->NumberParameters > 1 ? (DWORD)ep->ExceptionRecord->ExceptionInformation[1] : 0,
            c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp);
        DWORD *sp = (DWORD *)(uintptr_t)c->Esp; char line[512]; int n = 0;
        __try { for (int i = 0; i < 24; i++) n += sprintf(line + n, "%08lX ", sp[i]); } __except (1) {}
        line[n] = 0;
        LOG("  stack: %s", line);
        LOG("  ghoulies.dll base %p, thread %lu", (void *)GetModuleHandleA("ghoulies.dll"), GetCurrentThreadId());
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static int find_disc(void) {
    wchar_t probe[MAX_PATH];
    wchar_t ini[MAX_PATH]; swprintf(ini, MAX_PATH, L"%s\\" GAME_INI, g_exe_dir);
    GetPrivateProfileStringW(L"paths", L"disc", L"", g_disc_dir, MAX_PATH, ini);
    if (g_disc_dir[0]) { swprintf(probe, MAX_PATH, L"%s\\default.xbe", g_disc_dir); if (PathFileExistsW(probe)) return 1; }
    wchar_t dir[MAX_PATH]; wcscpy(dir, g_exe_dir);
    for (int up = 0; up < 8; up++) {
        swprintf(probe, MAX_PATH, L"%s\\disc\\default.xbe", dir);
        if (PathFileExistsW(probe)) { swprintf(g_disc_dir, MAX_PATH, L"%s\\disc", dir); return 1; }
        if (!PathRemoveFileSpecW(dir)) break;
    }
    return 0;
}

HICON g_icon_big, g_icon_small;

__declspec(dllexport) int __cdecl RuntimeMain(void *lo, void *hi) {
    /* the stub's resources may live inside the range the XBE is copied over: load the icon first */
    g_icon_big = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_SHARED);
    g_icon_small = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED);
    GetModuleFileNameW(NULL, g_exe_dir, MAX_PATH); PathRemoveFileSpecW(g_exe_dir);
    wchar_t p[MAX_PATH]; swprintf(p, MAX_PATH, L"%s\\ghoulies.log", g_exe_dir); log_init(p);
    LOG(GAME_NAME_A " runtime start. reserve %p..%p", lo, hi);
    AddVectoredExceptionHandler(1, crash_handler);
    if (!find_disc()) fatal("Could not find the extracted disc (disc\\default.xbe). Set [paths] disc= in " GAME_NAME_A ".ini");
    swprintf(g_save_dir, MAX_PATH, L"%s\\hdd", g_exe_dir); CreateDirectoryW(g_save_dir, NULL);
    LOG("disc: %ls", g_disc_dir);
    timeBeginPeriod(1);

    DWORD old;
    if (!VirtualProtect(lo, (uint8_t *)hi - (uint8_t *)lo, PAGE_EXECUTE_READWRITE, &old)) fatal("VirtualProtect reserve failed %lu", GetLastError());
    swprintf(p, MAX_PATH, L"%s\\default.xbe", g_disc_dir);
    if (!xbe_load(p)) fatal("Failed to load default.xbe");
    thread_init_main();
    kernel_init();
    fs_init();
    kernel_patch_thunks();
    fs_thunks_install();
    hooks_install();
    FlushInstructionCache(GetCurrentProcess(), NULL, 0);
    window_init();
    thread_run_xbox_entry();     /* starts the title on its own thread */
    window_message_loop();       /* this thread pumps the window until exit */
    return 0;
}
