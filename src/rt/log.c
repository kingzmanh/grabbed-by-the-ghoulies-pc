#include "common.h"
#include <stdarg.h>
static FILE *g_log; static CRITICAL_SECTION g_log_cs;
void log_init(const wchar_t *path) {
    InitializeCriticalSection(&g_log_cs);
    g_log = _wfopen(path, L"w");
}
void logf_(const char *fmt, ...) {
    char buf[2048]; va_list ap; va_start(ap, fmt);
    int n = _vsnprintf(buf, sizeof(buf) - 2, fmt, ap); va_end(ap);
    if (n < 0) n = sizeof(buf) - 2;
    if (n == 0 || buf[n - 1] != '\n') { buf[n++] = '\n'; buf[n] = 0; }
    EnterCriticalSection(&g_log_cs);
    if (g_log) { fprintf(g_log, "[%5lu] %s", GetCurrentThreadId() % 100000, buf); fflush(g_log); }
    OutputDebugStringA(buf);
    LeaveCriticalSection(&g_log_cs);
}
void fatal(const char *fmt, ...) {
    char buf[2048]; va_list ap; va_start(ap, fmt);
    _vsnprintf(buf, sizeof(buf) - 1, fmt, ap); va_end(ap); buf[sizeof(buf) - 1] = 0;
    LOG("FATAL: %s", buf);
    if (!ini_int(L"debug", L"hidden", 0)) MessageBoxA(0, buf, GAME_NAME_A " - error", MB_ICONERROR);
    TerminateProcess(GetCurrentProcess(), 3);
    for (;;) {}
}
