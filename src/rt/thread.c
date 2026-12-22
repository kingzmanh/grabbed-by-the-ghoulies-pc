/* Game threads.
 * Xbox titles keep their TLS block at the top of the thread stack (TlsData = StackBase - TlsDataSize,
 * reached through fs:[4]) and XAPI reads KPCR/KTHREAD fields through fs:[0x20]/[0x24]/[0x28].
 * Every thread that runs title code therefore gets its own committed stack (TEB StackBase/StackLimit
 * are switched to it, so Windows SEH dispatch works) and a small per-thread KPCR/KTHREAD block.
 * The few fs:[0x20/0x24/0x28] instructions in XAPI are patched to call thunks returning those values. */
#include "common.h"
#ifdef DEMOS_RUNTIME
#include "gen_tables_demos.h"
#else
#include "gen_tables.h"
#endif

static DWORD g_tls = TLS_OUT_OF_INDEXES;
static CRITICAL_SECTION g_thr_cs;
static XThreadCtx *g_threads[256];
static uint32_t g_default_tls_size;

static void ctx_init(XThreadCtx *c) {
    *(uint32_t *)(c->kpcr + 0x1C) = (uint32_t)(uintptr_t)c->kpcr;          /* SelfPcr */
    *(uint32_t *)(c->kpcr + 0x20) = (uint32_t)(uintptr_t)(c->kpcr + 0x28); /* Prcb */
    *(uint32_t *)(c->kpcr + 0x24) = 0;                                      /* Irql = PASSIVE */
    *(uint32_t *)(c->kpcr + 0x28) = (uint32_t)(uintptr_t)c->kthread;        /* Prcb->CurrentThread */
    c->kthread[0] = 6;                                                       /* DISPATCHER_HEADER.Type = ThreadObject */
}

static void register_ctx(XThreadCtx *c) {
    EnterCriticalSection(&g_thr_cs);
    for (int i = 0; i < 256; i++) if (!g_threads[i]) { g_threads[i] = c; break; }
    LeaveCriticalSection(&g_thr_cs);
}
static void unregister_ctx(XThreadCtx *c) {
    EnterCriticalSection(&g_thr_cs);
    for (int i = 0; i < 256; i++) if (g_threads[i] == c) g_threads[i] = NULL;
    LeaveCriticalSection(&g_thr_cs);
}

XThreadCtx *thread_current(void) {
    XThreadCtx *c = (XThreadCtx *)TlsGetValue(g_tls);
    if (!c) {
        c = (XThreadCtx *)calloc(1, sizeof(*c));
        ctx_init(c);
        c->tid = GetCurrentThreadId();
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &c->handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
        *(uint32_t *)(c->kthread + 0x12C) = c->tid;
        TlsSetValue(g_tls, c);
        register_ctx(c);
    }
    return c;
}

XThreadCtx *thread_from_handle(HANDLE h) {
    if (h == (HANDLE)-2) return thread_current();
    DWORD tid = GetThreadId(h);
    XThreadCtx *r = NULL;
    EnterCriticalSection(&g_thr_cs);
    for (int i = 0; i < 256; i++) if (g_threads[i] && g_threads[i]->tid == tid) { r = g_threads[i]; break; }
    LeaveCriticalSection(&g_thr_cs);
    return r;
}

void thread_init_main(void) {
    g_tls = TlsAlloc();
    InitializeCriticalSection(&g_thr_cs);
    /* same TLS size computation as the title's mainCRTStartup */
    uint32_t *tls = (uint32_t *)XBOX_PTR(g_xbe.tls_dir);
    uint32_t raw = tls[1] - tls[0], zf = tls[4];
    g_default_tls_size = ((raw + zf + 0xF) & ~0xFu) + 4;
}

/* ---- stack switching ---- */
static void __declspec(noinline) call_on_stack(void *fn, void *a1, void *a2, uint8_t *stk) {
    __asm {
        mov ecx, stk
        mov dword ptr [ecx - 4], esp
        lea esp, [ecx - 4]
        push a2
        push a1
        call fn
        mov ecx, stk
        mov esp, dword ptr [ecx - 4]
    }
}

/* the first function on a title stack: errors nobody handles end up here, get logged and go to Windows as usual */
static LONG unhandled(EXCEPTION_POINTERS *ep) {
    LOG("UNHANDLED exception %08lX at %p, thread %lu", ep->ExceptionRecord->ExceptionCode, ep->ExceptionRecord->ExceptionAddress, GetCurrentThreadId());
    UnhandledExceptionFilter(ep);
    TerminateProcess(GetCurrentProcess(), ep->ExceptionRecord->ExceptionCode);
    return EXCEPTION_CONTINUE_SEARCH;
}
static void __cdecl title_first(void *fn, void **args) {
    __try { __asm {
        mov eax, args
        push esi
        mov esi, esp
        push dword ptr [eax + 4]
        push dword ptr [eax]
        call fn
        mov esp, esi
        pop esi
    } } __except (unhandled(GetExceptionInformation())) {}
}

typedef struct { void *old_base, *old_limit; EXCEPTION_REGISTRATION_RECORD *old_list; } TibSave;

static void run_on_game_stack(XThreadCtx *c, void *fn, void *a1, void *a2) {
    uint32_t size = c->stack_size < 0x10000 ? 0x10000 : c->stack_size;
    size = ((size + 0xFFFF) & ~0xFFFFu) + 0x100000;      /* generous: PC calling conventions use more stack */
    uint32_t tls = c->tls_size;
    c->stack_mem = (uint8_t *)VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!c->stack_mem) fatal("stack alloc failed");
    uint8_t *top = c->stack_mem + size;
    uint8_t *tls_data = top - tls;
    *(uint32_t *)(c->kthread + 0x28) = (uint32_t)(uintptr_t)tls_data;    /* KTHREAD.TlsData */
    NT_TIB *tib = (NT_TIB *)NtCurrentTeb();
    TibSave s = { tib->StackBase, tib->StackLimit, tib->ExceptionList };
    tib->StackBase = top; tib->StackLimit = c->stack_mem;
    uint8_t *sp = (uint8_t *)(((uintptr_t)tls_data - 0x30) & ~0xFu);
    /* Windows wants every exception chain to end with ntdll's own last record (SEHOP): put a copy of it on this stack */
    EXCEPTION_REGISTRATION_RECORD *last = s.old_list, *end = (EXCEPTION_REGISTRATION_RECORD *)(sp + 0x10);
    while (last->Next != (EXCEPTION_REGISTRATION_RECORD *)(intptr_t)-1) last = last->Next;
    *end = *last;
    tib->ExceptionList = end;
    void *args[2] = { a1, a2 };
    call_on_stack(title_first, fn, args, sp);
    tib->StackBase = s.old_base; tib->StackLimit = s.old_limit; tib->ExceptionList = s.old_list;
}

static DWORD WINAPI game_thread_proc(void *p) {
    XThreadCtx *c = (XThreadCtx *)p;
    TlsSetValue(g_tls, c);
    c->tid = GetCurrentThreadId();
    *(uint32_t *)(c->kthread + 0x12C) = c->tid;
    LOG("thread start: routine=%p ctx=%p system=%p stack=%X tls=%X", c->start_routine, c->start_ctx, c->system_routine, c->stack_size, c->tls_size);
    if (c->system_routine) run_on_game_stack(c, c->system_routine, c->start_routine, c->start_ctx);
    else run_on_game_stack(c, c->start_routine, c->start_ctx, NULL);
    LOG("thread return: routine=%p", c->start_routine);
    unregister_ctx(c);
    return 0;
}

XNTSTATUS thread_create(HANDLE *out_handle, HANDLE *out_tid, uint32_t stack, uint32_t tls_size,
                        void *start, void *ctx, BOOLEAN suspended, void *system_routine) {
    XThreadCtx *c = (XThreadCtx *)calloc(1, sizeof(*c));
    ctx_init(c);
    c->stack_size = stack; c->tls_size = tls_size ? tls_size : g_default_tls_size;
    c->start_routine = start; c->start_ctx = ctx; c->system_routine = system_routine;
    register_ctx(c);
    DWORD tid;
    HANDLE h = CreateThread(NULL, 0x10000, game_thread_proc, c, CREATE_SUSPENDED, &tid);
    if (!h) { unregister_ctx(c); free(c); return XSTATUS_NO_MEMORY; }
    c->handle = h; c->tid = tid;
    if (out_handle) *out_handle = h;
    if (out_tid) *out_tid = (HANDLE)(uintptr_t)tid;
    if (!suspended) ResumeThread(h);
    return XSTATUS_SUCCESS;
}

void thread_exit(XNTSTATUS status) {
    XThreadCtx *c = (XThreadCtx *)TlsGetValue(g_tls);
    LOG("thread exit status=%lX", status);
    if (c) unregister_ctx(c);
    ExitThread((DWORD)status);
}

void thread_run_xbox_entry(void) {
    uint32_t stack = *(uint32_t *)(g_xbe.hdr_copy + 0x130);
    HANDLE h;
    if (thread_create(&h, NULL, stack, 0, XBOX_PTR(g_xbe.entry), NULL, FALSE, NULL) != 0) fatal("entry thread failed");
    LOG("title entry thread started");
}

/* ---- fs: thunks ---- */
static uint32_t __stdcall fs_value(uint32_t off) {
    XThreadCtx *c = thread_current();
    return *(uint32_t *)(c->kpcr + off);
}
static __declspec(naked) void fs20_thunk(void) {
    __asm { pushfd
            push ecx
            push edx
            push 0x20
            call fs_value
            pop edx
            pop ecx
            popfd
            ret }
}
static __declspec(naked) void fs28_thunk(void) {
    __asm { pushfd
            push ecx
            push edx
            push 0x28
            call fs_value
            pop edx
            pop ecx
            popfd
            ret }
}
static __declspec(naked) void fs58_thunk(void) {   /* Prcb->DpcRoutineActive (DSound / XAPI "in a DPC?" checks): always 0 */
    __asm { pushfd
            push ecx
            push edx
            push 0x58
            call fs_value
            pop edx
            pop ecx
            popfd
            ret }
}
static __declspec(naked) void fs24_thunk(void) {
    __asm { pushfd
            push ecx
            push edx
            push 0x24
            call fs_value
            movzx eax, al
            pop edx
            pop ecx
            popfd
            ret }
}

void fs_thunks_install(void) {
    static const uint8_t p20[] = { 0x64, 0xA1, 0x20, 0, 0, 0 }, p28[] = { 0x64, 0xA1, 0x28, 0, 0, 0 },
                         p24[] = { 0x64, 0x0F, 0xB6, 0x05, 0x24, 0, 0, 0 }, p58[] = { 0x64, 0xA1, 0x58, 0, 0, 0 };
    for (size_t i = 0; i < sizeof(g_fs_sites) / sizeof(g_fs_sites[0]); i++) {
        uint32_t a = g_fs_sites[i].addr; uint8_t *p = (uint8_t *)XBOX_PTR(a);
        if (!a) continue;   /* empty table (not generated yet) */
        int k = g_fs_sites[i].kind;
        const uint8_t *want = k == 0x20 ? p20 : k == 0x28 ? p28 : k == 0x58 ? p58 : p24;
        if (memcmp(p, want, g_fs_sites[i].len)) fatal("fs site %08X mismatch", a);
        void *t = k == 0x20 ? (void *)fs20_thunk : k == 0x28 ? (void *)fs28_thunk : k == 0x58 ? (void *)fs58_thunk : (void *)fs24_thunk;
        p[0] = 0xE8; *(int32_t *)(p + 1) = (int32_t)((uintptr_t)t - (a + 5));
        for (uint32_t k = 5; k < g_fs_sites[i].len; k++) p[k] = 0x90;
    }
    LOG("fs thunks: %u sites", (unsigned)(sizeof(g_fs_sites) / sizeof(g_fs_sites[0])));
}

/* debug: log EIP and a short stack scan of every registered game thread */
void thread_dump_all(void) {
    EnterCriticalSection(&g_thr_cs);
    for (int i = 0; i < 256; i++) {
        XThreadCtx *c = g_threads[i];
        if (!c || c->tid == GetCurrentThreadId() || !c->handle) continue;
        if (SuspendThread(c->handle) == (DWORD)-1) continue;
        CONTEXT ctx; ctx.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(c->handle, &ctx)) {
            char line[1024]; int k = 0;
            DWORD *sp = (DWORD *)(uintptr_t)ctx.Esp;
            for (int j = 0; j < 400 && k < 900; j++) {
                DWORD v; __try { v = sp[j]; } __except (1) { break; }
                if (v >= 0x11000 && v < XBE_CODE_END) k += sprintf(line + k, "%08lX ", v);   /* title code return addresses */
            }
            line[k] = 0;
            LOG("thread %lu routine=%p eip=%08lX esp=%08lX | title frames: %s", c->tid, c->start_routine, ctx.Eip, ctx.Esp, line);
        }
        ResumeThread(c->handle);
    }
    LeaveCriticalSection(&g_thr_cs);
}

/* debug: statistical sampler of one thread's title-code call chain */
static DWORD WINAPI sampler_main(void *p) {
    HANDLE h = (HANDLE)p;
    struct { char key[200]; int n; } agg[128]; int na = 0;
    for (int s = 0; s < 400; s++) {
        Sleep(5);
        if (SuspendThread(h) == (DWORD)-1) break;
        CONTEXT ctx; ctx.ContextFlags = CONTEXT_FULL;
        char key[200]; int k = 0;
        if (GetThreadContext(h, &ctx)) {
            k += sprintf(key + k, "%08lX:", ctx.Eip >= 0x11000 && ctx.Eip < XBE_CODE_END ? ctx.Eip & ~0xFu : 0);
            DWORD *sp = (DWORD *)(uintptr_t)ctx.Esp; int found = 0;
            for (int j = 0; j < 2000 && found < 6; j++) { DWORD v; __try { v = sp[j]; } __except (1) { break; }
                if (v >= 0x11000 && v < XBE_GAME_CODE_END) { k += sprintf(key + k, " %08lX", v); found++; } }
        }
        ResumeThread(h);
        int i; for (i = 0; i < na; i++) if (!strcmp(agg[i].key, key)) { agg[i].n++; break; }
        if (i == na && na < 128) { strcpy(agg[na].key, key); agg[na].n = 1; na++; }
    }
    for (int i = 0; i < na; i++) if (agg[i].n >= 3) LOG("sample x%d: %s", agg[i].n, agg[i].key);
    return 0;
}
void thread_sample_current(void) {
    HANDLE h; DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
    CloseHandle(CreateThread(NULL, 0, sampler_main, h, 0, NULL));
}
