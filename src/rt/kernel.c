/* Xbox kernel (xboxkrnl.exe) exports used by the title, implemented on Win32.
 * File-system exports live in kfile.c. */
#include "common.h"
#include "gen_kexports.h"
#include <stdarg.h>
typedef struct { USHORT Length, MaximumLength; WCHAR *Buffer; } XUNICODE_STRING;

#define K(ret) __declspec(dllexport) ret NTAPI

/* ======================= data exports ======================= */
volatile ULONG g_KeTickCount;
static uint8_t  g_ExEventObjectType[64], g_IoFileObjectType[64], g_PsThreadObjectType[64], g_IdexChannelObject[256];
static ULONG    g_HalDiskCachePartitionCount = 3;
static ULONG    g_HalBootSMCVideoMode = 0;
static void    *g_LaunchDataPage = NULL;
static struct { ULONG Flags; UCHAR GpuRevision, McpRevision, r0, r1; } g_XboxHardwareInfo = { 0, 0xD3, 0xC3, 0, 0 };
static USHORT   g_XboxKrnlVersion[4] = { 1, 0, 5838, 1 };
static uint8_t  g_XboxHDKey[16], g_XboxSignatureKey[16] = { 0x57,0x71,0x2A,0x7E,0x3B,0x61,0x4D,0x18,0x10,0x2C,0x45,0x13,0x46,0x71,0x63,0x2E };
static uint8_t  g_XboxAlternateSignatureKeys[16 * 16], g_XePublicKeyData[284];
static char     g_imgname[] = "\\Device\\CdRom0\\" TITLE_XBE_A;
static XANSI_STRING g_XeImageFileName = { sizeof(g_imgname) - 1, sizeof(g_imgname), g_imgname };

/* ======================= helpers ======================= */
static DWORD timeout_ms(const LARGE_INTEGER *t) {
    if (!t) return INFINITE;
    LONGLONG v = t->QuadPart;
    if (v < 0) { LONGLONG ms = (-v + 9999) / 10000; return ms > 0x7FFFFFFF ? INFINITE - 1 : (DWORD)ms; }
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    LONGLONG now = ((LONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return v <= now ? 0 : (DWORD)((v - now + 9999) / 10000);
}
static XNTSTATUS wait_status(DWORD r, DWORD base_count) {
    if (r == WAIT_TIMEOUT) return XSTATUS_TIMEOUT;
    if (r == WAIT_IO_COMPLETION) return XSTATUS_USER_APC;
    if (r >= WAIT_ABANDONED_0 && r < WAIT_ABANDONED_0 + base_count) return XSTATUS_ABANDONED + (r - WAIT_ABANDONED_0);
    if (r == WAIT_FAILED) return XSTATUS_INVALID_HANDLE;
    return (XNTSTATUS)(r - WAIT_OBJECT_0);
}

/* map of Xbox in-memory dispatcher objects (KEVENT/KTIMER) to Windows events */
static CRITICAL_SECTION g_obj_cs;
static struct { void *obj; HANDLE h; } g_objmap[1024];
static HANDLE obj_handle(void *obj, int create) {
    HANDLE h = NULL;
    EnterCriticalSection(&g_obj_cs);
    for (int i = 0; i < 1024; i++) if (g_objmap[i].obj == obj) { h = g_objmap[i].h; break; }
    if (!h && create) {
        XDISPATCHER_HEADER *hd = (XDISPATCHER_HEADER *)obj;
        BOOL manual = (hd->Type == 0 || hd->Type == 8);
        h = CreateEventW(NULL, manual, hd->SignalState != 0, NULL);
        for (int i = 0; i < 1024; i++) if (!g_objmap[i].obj) { g_objmap[i].obj = obj; g_objmap[i].h = h; break; }
    }
    LeaveCriticalSection(&g_obj_cs);
    return h;
}

/* ======================= Av / Hal ======================= */
K(void *) AvGetSavedDataAddress(void) { return NULL; }
K(void) AvSendTVEncoderOption(void *regs, ULONG option, ULONG param, ULONG *result) {
    if (result) *result = (option == 6) ? 0x6 /* AV_PACK_STANDARD */ : 0;
}
K(ULONG) AvSetDisplayMode(void *regs, ULONG step, ULONG mode, ULONG fmt, ULONG pitch, ULONG fb) { return 0; }
K(void) AvSetSavedDataAddress(void *a) {}
__declspec(dllexport) ULONG __cdecl DbgPrint(const char *fmt, ...) {
    char b[1024]; va_list ap; va_start(ap, fmt); _vsnprintf(b, sizeof(b) - 1, fmt, ap); va_end(ap); b[1023] = 0;
    LOG("DbgPrint: %s", b); return 0;
}
K(ULONG) HalGetInterruptVector(ULONG bus, UCHAR *irql) { if (irql) *irql = (UCHAR)(26 - bus); return bus; }   /* vector = bus IRQ */
K(void) HalReadWritePCISpace(ULONG bus, ULONG slot, ULONG reg, void *buf, ULONG len, BOOLEAN write) { if (!write) memset(buf, 0, len); }
K(void) HalRegisterShutdownNotification(void *reg, BOOLEAN on) {}
K(void) HalReturnToFirmware(ULONG how) {
    LOG("HalReturnToFirmware(%lu) - title exit", how);
    if (g_LaunchDataPage) launch_other_title(g_LaunchDataPage);
    TerminateProcess(GetCurrentProcess(), 0);
}
K(void) HalInitiateShutdown(void) { LOG("HalInitiateShutdown"); TerminateProcess(GetCurrentProcess(), 0); }

/* ======================= Ex (pool, settings) ======================= */
K(void *) ExAllocatePoolWithTag(SIZE_T size, ULONG tag) { return HeapAlloc(GetProcessHeap(), 0, size ? size : 1); }
K(void) ExFreePool(void *p) { if (p) HeapFree(GetProcessHeap(), 0, p); }
K(ULONG) ExQueryPoolBlockSize(void *p) { return (ULONG)HeapSize(GetProcessHeap(), 0, p); }
K(XNTSTATUS) ExQueryNonVolatileSetting(ULONG index, ULONG *type, void *value, ULONG len, ULONG *reslen) {
    ULONG v = 0;
    switch (index) {
    case 0x07: v = 1; break;            /* XC_LANGUAGE: English */
    case 0x08: v = 0x00400000 | (ini_int(L"video", L"widescreen", 1) ? 0x00010000 : 0); break;   /* XC_VIDEO: 60Hz (+ dashboard "Widescreen") */
    case 0x09: v = 0; break;            /* XC_AUDIO: stereo */
    case 0x0A: v = 0; break;            /* parental control: none */
    case 0x103: v = 0x00400100; break;  /* XC_FACTORY_AV_REGION: NTSC-M */
    case 0x104: v = 1; break;           /* XC_FACTORY_GAME_REGION: North America */
    case 0x12: v = 1; break;            /* DVD region */
    default: v = 0; break;
    }
    if (type) *type = 4;
    if (value && len) { memset(value, 0, len); memcpy(value, &v, len < 4 ? len : 4); }
    if (reslen) *reslen = 4;
    return XSTATUS_SUCCESS;
}
K(XNTSTATUS) FscSetCacheSize(ULONG pages) { return XSTATUS_SUCCESS; }

/* ======================= Io symbolic links (kfile.c holds the table) ======================= */
XNTSTATUS fs_symlink_create(const XANSI_STRING *link, const XANSI_STRING *target);
XNTSTATUS fs_symlink_delete(const XANSI_STRING *link);
K(XNTSTATUS) IoCreateSymbolicLink(XANSI_STRING *link, XANSI_STRING *target) { return fs_symlink_create(link, target); }
K(XNTSTATUS) IoDeleteSymbolicLink(XANSI_STRING *link) { return fs_symlink_delete(link); }
__declspec(dllexport) void __fastcall IofCompleteRequest(void *irp, CHAR boost) {}

/* ======================= Ke: interrupts, DPCs, timers ======================= */
K(void) KeBugCheck(ULONG code) { fatal("KeBugCheck(%08lX)", code); }
/* No device interrupts: DirectSound is replaced natively, so nothing raises one. The current IRQL is kept in
 * the thread's fake KPCR (fs:[0x24]), where library code reads it directly. */
static void put_irql(UCHAR v) { *(uint32_t *)(thread_current()->kpcr + 0x24) = v; }
static UCHAR cur_irql(void) { return *(UCHAR *)(thread_current()->kpcr + 0x24); }
K(void) KeInitializeInterrupt(void *i, void *routine, void *ctx, ULONG vec, UCHAR irql, ULONG mode, BOOLEAN share) {}
K(BOOLEAN) KeConnectInterrupt(void *i) { return TRUE; }
K(BOOLEAN) KeDisconnectInterrupt(void *i) { return TRUE; }
K(BOOLEAN) KeSynchronizeExecution(void *intr, BOOLEAN (NTAPI *routine)(void *), void *ctx) { return routine(ctx); }
__declspec(dllexport) UCHAR __fastcall KfRaiseIrql(UCHAR irql) { UCHAR old = cur_irql(); put_irql(irql); return old; }
__declspec(dllexport) void __fastcall KfLowerIrql(UCHAR irql) { put_irql(irql); }
K(UCHAR) KeRaiseIrqlToDpcLevel(void) { return KfRaiseIrql(2); }
K(XNTSTATUS) KeSaveFloatingPointState(void *s) { return XSTATUS_SUCCESS; }
K(XNTSTATUS) KeRestoreFloatingPointState(void *s) { return XSTATUS_SUCCESS; }

static CRITICAL_SECTION g_dpc_cs; static HANDLE g_dpc_event;
static volatile LONG g_dpc_running;
static XKDPC *g_dpc_queue[256]; static int g_dpc_count;
K(void) KeInitializeDpc(XKDPC *dpc, void *routine, void *ctx) {
    memset(dpc, 0, sizeof(*dpc)); dpc->Type = 19;
    dpc->DeferredRoutine = (void (NTAPI *)(XKDPC *, void *, void *, void *))routine; dpc->DeferredContext = ctx;
}
K(BOOLEAN) KeInsertQueueDpc(XKDPC *dpc, void *a1, void *a2) {
    BOOLEAN ok = FALSE;
    EnterCriticalSection(&g_dpc_cs);
    if (!dpc->Inserted && g_dpc_count < 256) { dpc->Inserted = 1; dpc->SystemArgument1 = a1; dpc->SystemArgument2 = a2; g_dpc_queue[g_dpc_count++] = dpc; ok = TRUE; }
    LeaveCriticalSection(&g_dpc_cs);
    if (ok) SetEvent(g_dpc_event);
    return ok;
}
K(BOOLEAN) KeRemoveQueueDpc(XKDPC *dpc) {
    BOOLEAN found = FALSE;
    EnterCriticalSection(&g_dpc_cs);
    for (int i = 0; i < g_dpc_count; i++) if (g_dpc_queue[i] == dpc) { g_dpc_queue[i] = g_dpc_queue[--g_dpc_count]; dpc->Inserted = 0; found = TRUE; break; }
    LeaveCriticalSection(&g_dpc_cs);
    return found;
}

/* timers: serviced by the DPC thread */
static XKTIMER *g_timers[128]; static LONGLONG g_timer_due[128];
static LONGLONG qpc_now100ns(void) {
    static LARGE_INTEGER f; LARGE_INTEGER c; if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c); return (LONGLONG)((double)c.QuadPart * 10000000.0 / (double)f.QuadPart);
}
K(void) KeInitializeTimerEx(XKTIMER *t, ULONG type) {
    memset(t, 0, sizeof(*t)); t->Header.Type = (UCHAR)(8 + type); t->Header.Size = sizeof(XKTIMER) / 4;
    t->Header.WaitListHead.Flink = t->Header.WaitListHead.Blink = &t->Header.WaitListHead;
}
K(BOOLEAN) KeCancelTimer(XKTIMER *t) {
    BOOLEAN was = FALSE;
    EnterCriticalSection(&g_dpc_cs);
    for (int i = 0; i < 128; i++) if (g_timers[i] == t) { g_timers[i] = NULL; was = TRUE; }
    t->Header.Inserted = 0;
    LeaveCriticalSection(&g_dpc_cs);
    return was;
}
static BOOLEAN set_timer(XKTIMER *t, LONGLONG due, LONG period, XKDPC *dpc) {
    BOOLEAN was = KeCancelTimer(t);
    LONGLONG now = qpc_now100ns(), at;
    if (due < 0) at = now - due;
    else { FILETIME ft; GetSystemTimeAsFileTime(&ft); LONGLONG sys = ((LONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime; at = now + (due > sys ? due - sys : 0); }
    EnterCriticalSection(&g_dpc_cs);
    t->Header.SignalState = 0; t->Header.Inserted = 1; t->Dpc = dpc; t->Period = period;
    HANDLE h = obj_handle(t, 0); if (h) ResetEvent(h);
    for (int i = 0; i < 128; i++) if (!g_timers[i]) { g_timers[i] = t; g_timer_due[i] = at; break; }
    LeaveCriticalSection(&g_dpc_cs);
    SetEvent(g_dpc_event);
    return was;
}
K(BOOLEAN) KeSetTimer(XKTIMER *t, LARGE_INTEGER due, XKDPC *dpc) { return set_timer(t, due.QuadPart, 0, dpc); }
K(BOOLEAN) KeSetTimerEx(XKTIMER *t, LARGE_INTEGER due, LONG period, XKDPC *dpc) { return set_timer(t, due.QuadPart, period, dpc); }

static void NTAPI dpc_thread_main(void *unused) {
    for (;;) {
        DWORD wait = INFINITE;
        LONGLONG now = qpc_now100ns();
        EnterCriticalSection(&g_dpc_cs);
        for (int i = 0; i < 128; i++) {
            XKTIMER *t = g_timers[i]; if (!t) continue;
            if (g_timer_due[i] <= now) {
                t->Header.SignalState = 1;
                HANDLE h = obj_handle(t, 0); if (h) SetEvent(h);
                if (t->Dpc && !t->Dpc->Inserted && g_dpc_count < 256) { t->Dpc->Inserted = 1; t->Dpc->SystemArgument1 = 0; t->Dpc->SystemArgument2 = 0; g_dpc_queue[g_dpc_count++] = t->Dpc; }
                if (t->Period > 0) g_timer_due[i] = now + (LONGLONG)t->Period * 10000;
                else { g_timers[i] = NULL; t->Header.Inserted = 0; }
            }
            if (g_timers[i]) { LONGLONG ms = (g_timer_due[i] - now) / 10000; DWORD w = ms < 0 ? 0 : (DWORD)ms; if (w < wait) wait = w; }
        }
        XKDPC *run[256]; int n = g_dpc_count;
        memcpy(run, g_dpc_queue, n * sizeof(XKDPC *)); g_dpc_count = 0;
        for (int i = 0; i < n; i++) run[i]->Inserted = 0;
        LeaveCriticalSection(&g_dpc_cs);
        if (n) InterlockedExchange(&g_dpc_running, 1);
        for (int i = 0; i < n; i++) {
            run[i]->DeferredRoutine(run[i], run[i]->DeferredContext, run[i]->SystemArgument1, run[i]->SystemArgument2);
        }
        InterlockedExchange(&g_dpc_running, 0);
        if (n == 0) WaitForSingleObject(g_dpc_event, wait);
    }
}

/* ======================= Ke: time, waits, events ======================= */
K(void) KeQuerySystemTime(LARGE_INTEGER *t) { FILETIME ft; GetSystemTimeAsFileTime(&ft); t->LowPart = ft.dwLowDateTime; t->HighPart = ft.dwHighDateTime; }
K(void) KeStallExecutionProcessor(ULONG us) {
    LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
    LONGLONG end = a.QuadPart + f.QuadPart * us / 1000000;
    do { YieldProcessor(); QueryPerformanceCounter(&b); } while (b.QuadPart < end);
}
K(XNTSTATUS) KeDelayExecutionThread(CHAR mode, BOOLEAN alertable, LARGE_INTEGER *interval) {
    DWORD ms = timeout_ms(interval);
    if (ms == 0 && !alertable) { SwitchToThread(); return XSTATUS_SUCCESS; }
    return SleepEx(ms, alertable) == WAIT_IO_COMPLETION ? XSTATUS_USER_APC : XSTATUS_SUCCESS;
}
K(LONG) KeSetEvent(XKEVENT *ev, LONG inc, BOOLEAN wait) {
    LONG prev = ev->Header.SignalState;
    ev->Header.SignalState = 1;
    SetEvent(obj_handle(ev, 1));
    return prev;
}
K(XNTSTATUS) KeWaitForSingleObject(void *obj, ULONG reason, CHAR mode, BOOLEAN alertable, LARGE_INTEGER *timeout) {
    XDISPATCHER_HEADER *hd = (XDISPATCHER_HEADER *)obj;
    HANDLE h;
    if (hd->Type == 6) { /* our KTHREAD: find owning ctx */
        XThreadCtx *c = (XThreadCtx *)((uint8_t *)obj - offsetof(XThreadCtx, kthread));
        h = c->handle;
    } else h = obj_handle(obj, 1);
    DWORD r = WaitForSingleObjectEx(h, timeout_ms(timeout), alertable);
    if (r == WAIT_OBJECT_0 && (hd->Type == 1 || hd->Type == 9)) hd->SignalState = 0;
    return wait_status(r, 1);
}
K(LONG) KeSetBasePriorityThread(void *kthread, LONG inc) {
    XThreadCtx *c = (XThreadCtx *)((uint8_t *)kthread - offsetof(XThreadCtx, kthread));
    LONG old = c->priority; c->priority = inc;
    int p = inc >= 15 ? THREAD_PRIORITY_TIME_CRITICAL : inc <= -15 ? THREAD_PRIORITY_IDLE : inc > 2 ? 2 : inc < -2 ? -2 : inc;
    SetThreadPriority(c->handle, p);
    return old;
}

/* ======================= Mm ======================= */
#define CONTIG_BASE 0x80000000u
#define CONTIG_SIZE 0x08000000u
#define PHYS_FIRST  0x00600000u
static CRITICAL_SECTION g_mm_cs;
static struct { uint32_t start, size; } g_contig[4096]; static int g_ncontig;

uint32_t mm_virt_to_phys(uint32_t va) {
    if (va >= CONTIG_BASE && va < CONTIG_BASE + CONTIG_SIZE) return va - CONTIG_BASE;
    return va;
}
uint32_t mm_phys_to_virt(uint32_t p) {
    if (p >= CONTIG_BASE) return p;               /* already a VA */
    if (p < PHYS_FIRST) return p;                 /* XBE image is identity-mapped */
    if (p < CONTIG_SIZE) {                        /* contiguous allocation? */
        uint32_t va = CONTIG_BASE + p; int lo = 0, hi = g_ncontig - 1;
        while (lo <= hi) { int m = (lo + hi) / 2;
            if (va < g_contig[m].start) hi = m - 1; else if (va >= g_contig[m].start + g_contig[m].size) lo = m + 1; else return va; }
    }
    return p;                                     /* ordinary heap VA (Data = VA & 0x0FFFFFFF) */
}
void *mm_alloc_contiguous(uint32_t size, uint32_t align) {
    if (align < 0x1000) align = 0x1000;
    size = (size + 0xFFF) & ~0xFFFu;
    EnterCriticalSection(&g_mm_cs);
    uint32_t cand = CONTIG_BASE + PHYS_FIRST;
    int pos = 0;
    for (;;) {
        cand = (cand + align - 1) & ~(align - 1);
        while (pos < g_ncontig && g_contig[pos].start + g_contig[pos].size <= cand) pos++;
        if (pos < g_ncontig && g_contig[pos].start < cand + size) { cand = g_contig[pos].start + g_contig[pos].size; continue; }
        break;
    }
    if (cand + size > CONTIG_BASE + CONTIG_SIZE || g_ncontig >= 4096) { LeaveCriticalSection(&g_mm_cs); LOG("contiguous alloc %X failed", size); return NULL; }
    memmove(&g_contig[pos + 1], &g_contig[pos], (g_ncontig - pos) * sizeof(g_contig[0]));
    g_contig[pos].start = cand; g_contig[pos].size = size; g_ncontig++;
    LeaveCriticalSection(&g_mm_cs);
    void *p = VirtualAlloc((void *)(uintptr_t)cand, size, MEM_COMMIT, PAGE_READWRITE);
    if (!p) LOG("contiguous commit %08X+%X failed %lu", cand, size, GetLastError());
    memset((void *)(uintptr_t)cand, 0, size);
    return (void *)(uintptr_t)cand;
}
void mm_free_contiguous(void *p) {
    EnterCriticalSection(&g_mm_cs);
    for (int i = 0; i < g_ncontig; i++) if (g_contig[i].start == (uint32_t)(uintptr_t)p) {
        memmove(&g_contig[i], &g_contig[i + 1], (g_ncontig - i - 1) * sizeof(g_contig[0])); g_ncontig--; break;
    }
    LeaveCriticalSection(&g_mm_cs);
}
K(void *) MmAllocateContiguousMemory(ULONG size) { return mm_alloc_contiguous(size, 0x1000); }
K(void *) MmAllocateContiguousMemoryEx(ULONG size, ULONG lo, ULONG hi, ULONG align, ULONG prot) { return mm_alloc_contiguous(size, align); }
K(void) MmFreeContiguousMemory(void *p) { mm_free_contiguous(p); }
K(ULONG) MmGetPhysicalAddress(void *va) { return mm_virt_to_phys((uint32_t)(uintptr_t)va); }
K(void *) MmClaimGpuInstanceMemory(ULONG size, ULONG *avail) { if (avail) *avail = 0; return (void *)(uintptr_t)(CONTIG_BASE + 0x03FF0000); }
K(void) MmLockUnlockBufferPages(void *b, ULONG n, BOOLEAN unlock) {}
K(void) MmLockUnlockPhysicalPage(ULONG p, BOOLEAN unlock) {}
K(void) MmPersistContiguousMemory(void *b, ULONG n, BOOLEAN persist) {}
K(ULONG) MmQueryAddressProtect(void *va) { MEMORY_BASIC_INFORMATION m; return VirtualQuery(va, &m, sizeof(m)) ? m.Protect : 0; }
K(ULONG) MmQueryAllocationSize(void *p) {
    ULONG r = 0; EnterCriticalSection(&g_mm_cs);
    for (int i = 0; i < g_ncontig; i++) if (g_contig[i].start == (uint32_t)(uintptr_t)p) r = g_contig[i].size;
    LeaveCriticalSection(&g_mm_cs);
    if (!r) { MEMORY_BASIC_INFORMATION m; if (VirtualQuery(p, &m, sizeof(m))) r = (ULONG)m.RegionSize; }
    return r;
}
K(XNTSTATUS) MmQueryStatistics(ULONG *s) {
    if (!s || s[0] < 36) return XSTATUS_INVALID_PARAMETER;
    s[1] = 0x4000; s[2] = 0x2000; s[3] = 0x1000000; s[4] = 0x2000000; s[5] = 0; s[6] = 0x100; s[7] = 0x40; s[8] = 0x600;
    return XSTATUS_SUCCESS;
}
K(void) MmSetAddressProtect(void *base, ULONG size, ULONG prot) {
    uint32_t b = (uint32_t)(uintptr_t)base;
    if (b < XBE_RANGE_END) return;     /* keep the title image RWX */
    DWORD old; VirtualProtect(base, size, prot & 0xFF, &old);
}
K(XNTSTATUS) NtAllocateVirtualMemory(void **base, ULONG zerobits, SIZE_T *size, ULONG type, ULONG prot) {
    void *p = VirtualAlloc(*base, *size, type & (MEM_COMMIT | MEM_RESERVE | MEM_RESET | MEM_TOP_DOWN), (prot & 0xFF) ? (prot & 0xFF) : PAGE_READWRITE);
    if (!p) { LOG("NtAllocateVirtualMemory(%p,%X,%lX) failed %lu", *base, *size, type, GetLastError()); return XSTATUS_NO_MEMORY; }
    MEMORY_BASIC_INFORMATION m; VirtualQuery(p, &m, sizeof(m));
    *base = (type & MEM_RESERVE) ? m.AllocationBase : (void *)((uintptr_t)p & ~0xFFFu);
    *size = (*size + 0xFFF) & ~0xFFFu;
    return XSTATUS_SUCCESS;
}
K(XNTSTATUS) NtFreeVirtualMemory(void **base, SIZE_T *size, ULONG type) {
    if (!VirtualFree(*base, (type & MEM_RELEASE) ? 0 : *size, type)) return XSTATUS_INVALID_PARAMETER;
    return XSTATUS_SUCCESS;
}
K(XNTSTATUS) NtQueryVirtualMemory(void *base, MEMORY_BASIC_INFORMATION *mbi) {
    return VirtualQuery(base, mbi, sizeof(*mbi)) ? XSTATUS_SUCCESS : XSTATUS_INVALID_PARAMETER;
}

/* ======================= Nt sync objects / threads ======================= */
XNTSTATUS fs_close_special(HANDLE h);
K(XNTSTATUS) NtClose(HANDLE h) {
    if (fs_close_special(h) == XSTATUS_SUCCESS) return XSTATUS_SUCCESS;
    return CloseHandle(h) ? XSTATUS_SUCCESS : XSTATUS_INVALID_HANDLE;
}
static void ansi_name(XOBJECT_ATTRIBUTES *oa, char *out, size_t cap) {
    out[0] = 0;
    if (oa && oa->ObjectName && oa->ObjectName->Buffer) {
        size_t n = oa->ObjectName->Length < cap - 8 ? oa->ObjectName->Length : cap - 8;
        memcpy(out, "Ghoul_", 6); memcpy(out + 6, oa->ObjectName->Buffer, n); out[6 + n] = 0;
        for (char *p = out; *p; p++) if (*p == '\\') *p = '_';
    }
}
K(XNTSTATUS) NtCreateEvent(HANDLE *h, XOBJECT_ATTRIBUTES *oa, ULONG type, BOOLEAN initial) {
    char n[300]; ansi_name(oa, n, sizeof(n));
    *h = CreateEventA(NULL, type == 0, initial, n[0] ? n : NULL);
    return *h ? XSTATUS_SUCCESS : XSTATUS_UNSUCCESSFUL;
}
K(XNTSTATUS) NtSetEvent(HANDLE h, LONG *prev) { if (prev) *prev = 0; return SetEvent(h) ? XSTATUS_SUCCESS : XSTATUS_INVALID_HANDLE; }
K(XNTSTATUS) NtCreateMutant(HANDLE *h, XOBJECT_ATTRIBUTES *oa, BOOLEAN owner) {
    char n[300]; ansi_name(oa, n, sizeof(n));
    *h = CreateMutexA(NULL, owner, n[0] ? n : NULL);
    return *h ? XSTATUS_SUCCESS : XSTATUS_UNSUCCESSFUL;
}
K(XNTSTATUS) NtReleaseMutant(HANDLE h, LONG *prev) { if (prev) *prev = 0; return ReleaseMutex(h) ? XSTATUS_SUCCESS : 0xC0000046; }
int fs_file_busy(HANDLE h, DWORD timeout_ms);   /* kfile.c: overlapped reads still completing */
K(XNTSTATUS) NtWaitForSingleObjectEx(HANDLE h, CHAR mode, BOOLEAN alertable, LARGE_INTEGER *timeout) {
    if (fs_file_busy(h, timeout_ms(timeout))) return XSTATUS_TIMEOUT;
    return wait_status(WaitForSingleObjectEx(h, timeout_ms(timeout), alertable), 1);
}
K(XNTSTATUS) NtWaitForSingleObject(HANDLE h, BOOLEAN alertable, LARGE_INTEGER *timeout) {
    if (fs_file_busy(h, timeout_ms(timeout))) return XSTATUS_TIMEOUT;
    return wait_status(WaitForSingleObjectEx(h, timeout_ms(timeout), alertable), 1);
}
K(XNTSTATUS) NtWaitForMultipleObjectsEx(ULONG n, HANDLE *hs, ULONG waitType, CHAR mode, BOOLEAN alertable, LARGE_INTEGER *timeout) {
    return wait_status(WaitForMultipleObjectsEx(n, hs, waitType == 0 /* WaitAll */, timeout_ms(timeout), alertable), n);
}
K(XNTSTATUS) NtYieldExecution(void) { SwitchToThread(); return XSTATUS_SUCCESS; }
K(XNTSTATUS) NtResumeThread(HANDLE h, ULONG *prev) { DWORD r = ResumeThread(h); if (prev) *prev = r; return r == (DWORD)-1 ? XSTATUS_INVALID_HANDLE : XSTATUS_SUCCESS; }
K(XNTSTATUS) NtSuspendThread(HANDLE h, ULONG *prev) { DWORD r = SuspendThread(h); if (prev) *prev = r; return r == (DWORD)-1 ? XSTATUS_INVALID_HANDLE : XSTATUS_SUCCESS; }
K(XNTSTATUS) PsCreateSystemThreadEx(HANDLE *h, ULONG ext, ULONG kstack, ULONG tls, HANDLE *tid, void *start, void *ctx,
                                     BOOLEAN suspended, BOOLEAN dbg, void *system_routine) {
    return thread_create(h, tid, kstack, tls, start, ctx, suspended, system_routine);
}
K(void) PsTerminateSystemThread(XNTSTATUS st) { thread_exit(st); }

/* ======================= Ob ======================= */
typedef struct { XKEVENT ev; HANDLE h; } ObEventWrap;
K(XNTSTATUS) ObReferenceObjectByHandle(HANDLE h, void *type, void **out) {
    if (type == g_PsThreadObjectType || h == (HANDLE)-2 || GetThreadId(h)) {
        XThreadCtx *c = thread_from_handle(h);
        if (c) { *out = c->kthread; return XSTATUS_SUCCESS; }
    }
    /* events and other waitables: wrap the Windows handle in a dispatcher object */
    ObEventWrap *w = (ObEventWrap *)calloc(1, sizeof(*w));
    w->ev.Header.Type = 0; w->h = h;
    EnterCriticalSection(&g_obj_cs);
    for (int i = 0; i < 1024; i++) if (!g_objmap[i].obj) { g_objmap[i].obj = w; g_objmap[i].h = h; break; }
    LeaveCriticalSection(&g_obj_cs);
    *out = w;
    return XSTATUS_SUCCESS;
}
__declspec(dllexport) void __fastcall ObfDereferenceObject(void *o) {}

/* ======================= Rtl ======================= */
/* Xbox RTL_CRITICAL_SECTION (0x1C bytes, may be statically initialised by the title) is left untouched
 * apart from its bookkeeping fields; the real lock is a Windows CRITICAL_SECTION found by address. */
typedef struct { ULONG raw[4]; LONG LockCount, RecursionCount; HANDLE OwningThread; } XRTL_CS;
#define CS_TAB 16384
static void *volatile g_cs_key[CS_TAB]; static CRITICAL_SECTION *volatile g_cs_val[CS_TAB];
static CRITICAL_SECTION *xcs_get(XRTL_CS *x) {
    uint32_t h = ((uint32_t)(uintptr_t)x * 2654435761u) >> 18;
    for (;;) {
        void *k = g_cs_key[h];
        if (k == x) { CRITICAL_SECTION *v; while (!(v = g_cs_val[h])) YieldProcessor(); return v; }
        if (!k) {
            if (InterlockedCompareExchangePointer((void *volatile *)&g_cs_key[h], x, NULL) == NULL) {
                CRITICAL_SECTION *n = (CRITICAL_SECTION *)malloc(sizeof(*n)); InitializeCriticalSectionAndSpinCount(n, 2000);
                g_cs_val[h] = n; return n;
            }
            continue;
        }
        h = (h + 1) & (CS_TAB - 1);
    }
}
K(void) RtlInitializeCriticalSection(XRTL_CS *x) {
    xcs_get(x);
    x->raw[0] = 0x00040001; x->raw[1] = 0; x->raw[2] = (ULONG)(uintptr_t)&x->raw[2]; x->raw[3] = (ULONG)(uintptr_t)&x->raw[2];
    x->LockCount = -1; x->RecursionCount = 0; x->OwningThread = 0;
}
K(void) RtlEnterCriticalSection(XRTL_CS *x) {
    EnterCriticalSection(xcs_get(x));
    x->RecursionCount++; x->LockCount++; x->OwningThread = (HANDLE)(uintptr_t)GetCurrentThreadId();
}
K(void) RtlLeaveCriticalSection(XRTL_CS *x) {
    if (--x->RecursionCount == 0) x->OwningThread = 0;
    x->LockCount--;
    LeaveCriticalSection(xcs_get(x));
}
K(ULONG) RtlCompareMemoryUlong(void *src, ULONG len, ULONG pat) {
    ULONG *p = (ULONG *)src, n = 0; for (ULONG i = 0; i < len / 4; i++) { if (p[i] != pat) break; n += 4; } return n;
}
K(BOOLEAN) RtlEqualString(XANSI_STRING *a, XANSI_STRING *b, BOOLEAN ci) {
    if (a->Length != b->Length) return FALSE;
    return (ci ? _strnicmp(a->Buffer, b->Buffer, a->Length) : strncmp(a->Buffer, b->Buffer, a->Length)) == 0;
}
K(void) RtlInitAnsiString(XANSI_STRING *s, const char *src) {
    s->Buffer = (char *)src;
    if (src) { size_t n = strlen(src); s->Length = (USHORT)n; s->MaximumLength = (USHORT)(n + 1); } else s->Length = s->MaximumLength = 0;
}
K(XNTSTATUS) RtlUnicodeStringToAnsiString(XANSI_STRING *d, XUNICODE_STRING *s, BOOLEAN alloc) {
    int n = s->Length / 2;
    if (alloc) { d->Buffer = (char *)HeapAlloc(GetProcessHeap(), 0, n + 1); d->MaximumLength = (USHORT)(n + 1); }
    if (n >= d->MaximumLength) n = d->MaximumLength - 1;
    for (int i = 0; i < n; i++) d->Buffer[i] = (char)s->Buffer[i];
    d->Buffer[n] = 0; d->Length = (USHORT)n;
    return XSTATUS_SUCCESS;
}
K(XNTSTATUS) RtlAnsiStringToUnicodeString(XUNICODE_STRING *d, XANSI_STRING *s, BOOLEAN alloc) {
    int n = s->Length;
    if (alloc) { d->Buffer = (WCHAR *)HeapAlloc(GetProcessHeap(), 0, (n + 1) * 2); d->MaximumLength = (USHORT)((n + 1) * 2); }
    if ((n + 1) * 2 > d->MaximumLength) n = d->MaximumLength / 2 - 1;
    for (int i = 0; i < n; i++) d->Buffer[i] = (unsigned char)s->Buffer[i];
    d->Buffer[n] = 0; d->Length = (USHORT)(n * 2);
    return XSTATUS_SUCCESS;
}
K(LONG) RtlCompareString(XANSI_STRING *a, XANSI_STRING *b, BOOLEAN ci) {
    int n = a->Length < b->Length ? a->Length : b->Length;
    for (int i = 0; i < n; i++) {
        int x = (unsigned char)a->Buffer[i], y = (unsigned char)b->Buffer[i];
        if (ci) { x = toupper(x); y = toupper(y); }
        if (x != y) return x - y;
    }
    return (LONG)a->Length - (LONG)b->Length;
}
K(BOOLEAN) HalIsResetOrShutdownPending(void) { return FALSE; }
K(void *) MmAllocateSystemMemory(ULONG size, ULONG prot) { return VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); }
K(ULONG) MmFreeSystemMemory(void *p, ULONG size) { VirtualFree(p, 0, MEM_RELEASE); return (size + 0xFFF) >> 12; }
K(LONG) KeQueryBasePriorityThread(void *kthread) { return ((XThreadCtx *)((uint8_t *)kthread - offsetof(XThreadCtx, kthread)))->priority; }
K(BOOLEAN) KeSetDisableBoostThread(void *kthread, BOOLEAN disable) { return FALSE; }
/* memory-unit driver internals of XAPI (the PC input layer replaces the device code) */
K(XNTSTATUS) IoCreateDevice(void *drv, ULONG ext, XANSI_STRING *name, ULONG type, BOOLEAN excl, void **out) { if (out) *out = NULL; return XSTATUS_NO_MEMORY; }
K(XNTSTATUS) IoInvalidDeviceRequest(void *dev, void *irp) { return XSTATUS_INVALID_DEVICE_REQUEST; }
K(void) IoStartPacket(void *dev, void *irp, ULONG *key) {}
K(void) IoStartNextPacket(void *dev) {}
K(void) IoMarkIrpMustComplete(void *irp) {}
typedef ULONG (NTAPI *RtlNtStatusToDosError_t)(LONG);
typedef void (NTAPI *RtlRaiseException_t)(EXCEPTION_RECORD *);
static RtlNtStatusToDosError_t p_RtlNtStatusToDosError; static RtlRaiseException_t p_RtlRaiseException;
K(ULONG) XRtlNtStatusToDosError(LONG st) { return p_RtlNtStatusToDosError(st); }
K(void) XRtlRaiseException(EXCEPTION_RECORD *r) { p_RtlRaiseException(r); }
K(void) XRtlUnwind(void *frame, void *target, EXCEPTION_RECORD *rec, void *ret) { RtlUnwind(frame, target, rec, ret); }

/* ======================= Xe / Xc ======================= */
K(XNTSTATUS) XeLoadSection(uint8_t *sec) { InterlockedIncrement((LONG *)(sec + 24)); return XSTATUS_SUCCESS; }
K(XNTSTATUS) XeUnloadSection(uint8_t *sec) { if (*(LONG *)(sec + 24) > 0) InterlockedDecrement((LONG *)(sec + 24)); return XSTATUS_SUCCESS; }

/* SHA-1 (own implementation) */
typedef struct { uint32_t h[5]; uint64_t len; uint8_t buf[64]; uint32_t n; } Sha1;
#define ROL(x, c) (((x) << (c)) | ((x) >> (32 - (c))))
static void sha1_block(Sha1 *s, const uint8_t *p) {
    uint32_t w[80], a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
    for (int i = 0; i < 16; i++) w[i] = (p[i * 4] << 24) | (p[i * 4 + 1] << 16) | (p[i * 4 + 2] << 8) | p[i * 4 + 3];
    for (int i = 16; i < 80; i++) w[i] = ROL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; } else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; } else { f = b ^ c ^ d; k = 0xCA62C1D6; }
        uint32_t t = ROL(a, 5) + f + e + k + w[i]; e = d; d = c; c = ROL(b, 30); b = a; a = t;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e;
}
K(void) XcSHAInit(Sha1 *s) { s->h[0] = 0x67452301; s->h[1] = 0xEFCDAB89; s->h[2] = 0x98BADCFE; s->h[3] = 0x10325476; s->h[4] = 0xC3D2E1F0; s->len = 0; s->n = 0; }
K(void) XcSHAUpdate(Sha1 *s, const uint8_t *d, ULONG n) {
    s->len += n;
    while (n) { uint32_t k = 64 - s->n; if (k > n) k = n; memcpy(s->buf + s->n, d, k); s->n += k; d += k; n -= k; if (s->n == 64) { sha1_block(s, s->buf); s->n = 0; } }
}
K(void) XcSHAFinal(Sha1 *s, uint8_t *out) {
    uint64_t bits = s->len * 8; uint8_t pad = 0x80, z = 0;
    XcSHAUpdate(s, &pad, 1); while (s->n != 56) XcSHAUpdate(s, &z, 1);
    uint8_t L[8]; for (int i = 0; i < 8; i++) L[i] = (uint8_t)(bits >> (56 - 8 * i)); XcSHAUpdate(s, L, 8);
    for (int i = 0; i < 5; i++) { out[i * 4] = s->h[i] >> 24; out[i * 4 + 1] = s->h[i] >> 16; out[i * 4 + 2] = s->h[i] >> 8; out[i * 4 + 3] = s->h[i]; }
}
K(void) XcHMAC(const uint8_t *key, ULONG klen, const uint8_t *d1, ULONG l1, const uint8_t *d2, ULONG l2, uint8_t *out) {
    uint8_t k[64] = { 0 }, ip[64], op[64], inner[20]; Sha1 s;
    if (klen > 64) { XcSHAInit(&s); XcSHAUpdate(&s, key, klen); XcSHAFinal(&s, k); } else memcpy(k, key, klen);
    for (int i = 0; i < 64; i++) { ip[i] = k[i] ^ 0x36; op[i] = k[i] ^ 0x5C; }
    XcSHAInit(&s); XcSHAUpdate(&s, ip, 64); if (d1) XcSHAUpdate(&s, d1, l1); if (d2) XcSHAUpdate(&s, d2, l2); XcSHAFinal(&s, inner);
    XcSHAInit(&s); XcSHAUpdate(&s, op, 64); XcSHAUpdate(&s, inner, 20); XcSHAFinal(&s, out);
}
K(BOOLEAN) XcVerifyPKCS1Signature(void *sig, void *pub, void *digest) { return TRUE; }

void *kfile_lookup(const char *name);

/* ======================= export table ======================= */
typedef struct { const char *name; void *ptr; } KExport;
static const KExport g_kimpl[] = {
#define E(n) { #n, (void *)n }
    E(AvGetSavedDataAddress), E(AvSendTVEncoderOption), E(AvSetDisplayMode), E(AvSetSavedDataAddress), E(DbgPrint),
    E(ExAllocatePoolWithTag), E(ExFreePool), E(ExQueryPoolBlockSize), E(ExQueryNonVolatileSetting), E(FscSetCacheSize),
    E(HalGetInterruptVector), E(HalReadWritePCISpace), E(HalRegisterShutdownNotification), E(HalReturnToFirmware), E(HalInitiateShutdown),
    E(IoCreateSymbolicLink), E(IoDeleteSymbolicLink), E(IofCompleteRequest),
    E(KeBugCheck), E(KeCancelTimer), E(KeConnectInterrupt), E(KeDelayExecutionThread), E(KeDisconnectInterrupt), E(KeInitializeDpc),
    E(KeInitializeInterrupt), E(KeInitializeTimerEx), E(KeInsertQueueDpc), E(KeQuerySystemTime), E(KeRaiseIrqlToDpcLevel), E(KeRemoveQueueDpc),
    E(KeRestoreFloatingPointState), E(KeSaveFloatingPointState), E(KeSetBasePriorityThread), E(KeSetEvent), E(KeSetTimer), E(KeSetTimerEx),
    E(KeStallExecutionProcessor), E(KeSynchronizeExecution), E(KeWaitForSingleObject), E(KfRaiseIrql), E(KfLowerIrql),
    E(MmAllocateContiguousMemory), E(MmAllocateContiguousMemoryEx), E(MmClaimGpuInstanceMemory), E(MmFreeContiguousMemory),
    E(MmGetPhysicalAddress), E(MmLockUnlockBufferPages), E(MmLockUnlockPhysicalPage), E(MmPersistContiguousMemory), E(MmQueryAddressProtect),
    E(MmQueryAllocationSize), E(MmQueryStatistics), E(MmSetAddressProtect),
    E(NtAllocateVirtualMemory), E(NtClose), E(NtCreateEvent), E(NtCreateMutant),
    E(NtFreeVirtualMemory),
    E(NtQueryVirtualMemory),
    E(NtReleaseMutant), E(NtResumeThread), E(NtSetEvent),
    E(NtSuspendThread), E(NtWaitForMultipleObjectsEx), E(NtWaitForSingleObject), E(NtWaitForSingleObjectEx), E(NtYieldExecution),
    E(ObReferenceObjectByHandle), E(ObfDereferenceObject), E(PsCreateSystemThreadEx), E(PsTerminateSystemThread),
    E(RtlCompareMemoryUlong), E(RtlEnterCriticalSection), E(RtlEqualString), E(RtlInitAnsiString), E(RtlInitializeCriticalSection),
    E(RtlLeaveCriticalSection), E(RtlUnicodeStringToAnsiString),
    E(RtlAnsiStringToUnicodeString), E(RtlCompareString), E(HalIsResetOrShutdownPending), E(MmAllocateSystemMemory), E(MmFreeSystemMemory),
    E(KeQueryBasePriorityThread), E(KeSetDisableBoostThread), E(IoCreateDevice), E(IoInvalidDeviceRequest), E(IoStartPacket),
    E(IoStartNextPacket), E(IoMarkIrpMustComplete),
    { "RtlNtStatusToDosError", (void *)XRtlNtStatusToDosError }, { "RtlRaiseException", (void *)XRtlRaiseException }, { "RtlUnwind", (void *)XRtlUnwind },
    E(XeLoadSection), E(XeUnloadSection), E(XcSHAInit), E(XcSHAUpdate), E(XcSHAFinal), E(XcHMAC), E(XcVerifyPKCS1Signature),
    /* data */
    { "ExEventObjectType", g_ExEventObjectType }, { "IoFileObjectType", g_IoFileObjectType }, { "PsThreadObjectType", g_PsThreadObjectType },
    { "IdexChannelObject", g_IdexChannelObject }, { "HalDiskCachePartitionCount", &g_HalDiskCachePartitionCount },
    { "HalBootSMCVideoMode", &g_HalBootSMCVideoMode }, { "KeTickCount", (void *)&g_KeTickCount }, { "LaunchDataPage", &g_LaunchDataPage },
    { "XboxHardwareInfo", &g_XboxHardwareInfo }, { "XboxKrnlVersion", g_XboxKrnlVersion }, { "XboxHDKey", g_XboxHDKey },
    { "XboxSignatureKey", g_XboxSignatureKey }, { "XboxAlternateSignatureKeys", g_XboxAlternateSignatureKeys },
    { "XePublicKeyData", g_XePublicKeyData }, { "XeImageFileName", &g_XeImageFileName },
#undef E
};

/* unimplemented-ordinal traps */
static void __stdcall kernel_trap(uint32_t ord) { fatal("Unimplemented Xbox kernel export #%u %s", ord, g_kexport_names[ord] ? g_kexport_names[ord] : "?"); }

static DWORD WINAPI tick_thread(void *p) {
    DWORD start = timeGetTime();
    for (;;) { g_KeTickCount = timeGetTime() - start + 1000; Sleep(1); }
}

void kernel_init(void) {
    InitializeCriticalSection(&g_obj_cs); InitializeCriticalSection(&g_dpc_cs); InitializeCriticalSection(&g_mm_cs);
    g_dpc_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    p_RtlNtStatusToDosError = (RtlNtStatusToDosError_t)GetProcAddress(nt, "RtlNtStatusToDosError");
    p_RtlRaiseException = (RtlRaiseException_t)GetProcAddress(nt, "RtlRaiseException");
    g_KeTickCount = 1000;
    /* low "physical" window (VA 0x80000000..0x80600000): XAPI inspects the kernel PE header at 0x80010000 */
    VirtualAlloc((void *)0x80000000, PHYS_FIRST, MEM_COMMIT, PAGE_READWRITE);
    {
        uint8_t *k = (uint8_t *)0x80010000;
        k[0] = 'M'; k[1] = 'Z'; *(uint32_t *)(k + 0x3C) = 0x80;
        uint8_t *nt = k + 0x80; memcpy(nt, "PE  ", 4);
        *(uint16_t *)(nt + 4) = 0x14C; *(uint16_t *)(nt + 6) = 1; *(uint16_t *)(nt + 0x14) = 0xE0;
        uint8_t *sh = nt + 0x18 + 0xE0; memcpy(sh, ".text", 5);
    }
    const void *launch = launch_resume_page();
    if (launch) { g_LaunchDataPage = mm_alloc_contiguous(LAUNCH_PAGE_SIZE, 0x1000); memcpy(g_LaunchDataPage, launch, LAUNCH_PAGE_SIZE); }
    CloseHandle(CreateThread(NULL, 0, tick_thread, NULL, 0, NULL));
    HANDLE h; thread_create(&h, NULL, 0x10000, 0, (void *)dpc_thread_main, NULL, FALSE, NULL);
    SetThreadPriority(h, THREAD_PRIORITY_ABOVE_NORMAL);
}

void kernel_patch_thunks(void) {
    uint32_t *t = (uint32_t *)XBOX_PTR(g_xbe.kthunk);
    uint8_t *traps = (uint8_t *)VirtualAlloc(NULL, 0x4000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    int n = 0, missing = 0;
    for (; t[n]; n++) {
        uint32_t ord = t[n] & 0x7FFFFFFF;
        const char *name = ord < 400 ? g_kexport_names[ord] : NULL;
        void *impl = NULL;
        for (size_t i = 0; name && i < sizeof(g_kimpl) / sizeof(g_kimpl[0]); i++) if (!strcmp(g_kimpl[i].name, name)) { impl = g_kimpl[i].ptr; break; }
        if (!impl && name) impl = kfile_lookup(name);
        if (!impl) {
            uint8_t *s = traps + n * 16;   /* push ord; call kernel_trap */
            s[0] = 0x68; *(uint32_t *)(s + 1) = ord;
            s[5] = 0xE8; *(int32_t *)(s + 6) = (int32_t)((uintptr_t)kernel_trap - ((uintptr_t)s + 10));
            impl = s; missing++;
            LOG("kernel: #%u %s NOT implemented", ord, name ? name : "?");
        }
        t[n] = (uint32_t)(uintptr_t)impl;
    }
    LOG("kernel thunks: %d imports, %d unimplemented", n, missing);
}
