/* Xbox kernel file-system exports on Win32 files.
 * Object names: \??\X: symbolic links -> \Device\CdRom0 (extracted disc, read-only)
 *               \Device\Harddisk0\PartitionN -> <exe>\hdd\PartitionN  (save data, cache) */
#include "common.h"

#define K(ret) ret NTAPI

typedef struct { char link[64]; char target[260]; } SymLink;
static SymLink g_links[32]; static int g_nlinks;
static CRITICAL_SECTION g_fs_cs;
int g_verbose;

typedef struct FileEnt { HANDLE h; wchar_t path[MAX_PATH]; int is_dir; HANDLE find; int find_done; int del_on_close; int readonly; } FileEnt;
static FileEnt *g_files[2048];

/* special (non-Windows) handles for symbolic link objects */
#define SPECIAL_BASE 0x7EE00000u
static int g_link_handles[64];

static FileEnt *fe_get(HANDLE h) {
    FileEnt *r = NULL; EnterCriticalSection(&g_fs_cs);
    for (int i = 0; i < 2048; i++) if (g_files[i] && g_files[i]->h == h) { r = g_files[i]; break; }
    LeaveCriticalSection(&g_fs_cs); return r;
}
static void fe_add(FileEnt *e) {
    EnterCriticalSection(&g_fs_cs);
    for (int i = 0; i < 2048; i++) if (!g_files[i]) { g_files[i] = e; break; }
    LeaveCriticalSection(&g_fs_cs);
}
static void fe_remove(FileEnt *e) {
    EnterCriticalSection(&g_fs_cs);
    for (int i = 0; i < 2048; i++) if (g_files[i] == e) g_files[i] = NULL;
    LeaveCriticalSection(&g_fs_cs);
}

static void astr(const XANSI_STRING *s, char *out, size_t cap) {
    size_t n = 0; if (s && s->Buffer) { n = s->Length < cap - 1 ? s->Length : cap - 1; memcpy(out, s->Buffer, n); }
    out[n] = 0;
}

XNTSTATUS fs_symlink_create(const XANSI_STRING *link, const XANSI_STRING *target) {
    char l[64], t[260]; astr(link, l, sizeof(l)); astr(target, t, sizeof(t));
    EnterCriticalSection(&g_fs_cs);
    int i; for (i = 0; i < g_nlinks; i++) if (!_stricmp(g_links[i].link, l)) break;
    if (i == g_nlinks && g_nlinks < 32) g_nlinks++;
    if (i < 32) { strcpy(g_links[i].link, l); strcpy(g_links[i].target, t); }
    LeaveCriticalSection(&g_fs_cs);
    if (g_verbose) LOG("IoCreateSymbolicLink %s -> %s", l, t);
    return XSTATUS_SUCCESS;
}
XNTSTATUS fs_symlink_delete(const XANSI_STRING *link) {
    char l[64]; astr(link, l, sizeof(l));
    EnterCriticalSection(&g_fs_cs);
    for (int i = 0; i < g_nlinks; i++) if (!_stricmp(g_links[i].link, l)) { g_links[i] = g_links[--g_nlinks]; break; }
    LeaveCriticalSection(&g_fs_cs);
    return XSTATUS_SUCCESS;
}

void fs_init(void) {
    InitializeCriticalSection(&g_fs_cs);
    g_verbose = ini_int(L"debug", L"verbose", 0);
    XANSI_STRING l = { 6, 7, "\\??\\D:" }, t = { 14, 15, "\\Device\\CdRom0" };
    fs_symlink_create(&l, &t);
    wchar_t p[MAX_PATH];
    for (int i = 0; i <= 5; i++) { swprintf(p, MAX_PATH, L"%s\\Partition%d", g_save_dir, i); CreateDirectoryW(p, NULL); }
}

/* Resolve an Xbox object path to a host path. *is_root set when the name is a bare device. */
static XNTSTATUS resolve(const char *in, wchar_t *out, size_t cap, int *is_root, int *readonly) {
    char path[600]; strncpy(path, in, sizeof(path) - 1); path[sizeof(path) - 1] = 0;
    for (char *c = path; *c; c++) if (*c == '/') *c = '\\';
    for (int depth = 0; depth < 4; depth++) {
        int changed = 0;
        EnterCriticalSection(&g_fs_cs);
        for (int i = 0; i < g_nlinks; i++) {
            size_t n = strlen(g_links[i].link);
            if (!_strnicmp(path, g_links[i].link, n) && (path[n] == 0 || path[n] == '\\')) {
                char tmp[600]; snprintf(tmp, sizeof(tmp), "%s%s", g_links[i].target, path + n); strcpy(path, tmp); changed = 1; break;
            }
        }
        LeaveCriticalSection(&g_fs_cs);
        if (!changed) break;
    }
    /* bare drive letter forms "D:\x" (should already be \??\D:) */
    if (path[0] && path[1] == ':') { char tmp[600]; snprintf(tmp, sizeof(tmp), "\\??\\%s", path); return resolve(tmp, out, cap, is_root, readonly); }
    const char *rest = NULL; wchar_t base[MAX_PATH];
    *readonly = 0;
    if (!_strnicmp(path, "\\Device\\CdRom0", 14)) { rest = path + 14; wcscpy(base, g_disc_dir); *readonly = 1; }
    else if (!_strnicmp(path, "\\Device\\Harddisk0\\Partition", 27)) {
        int n = path[27] - '0'; rest = path + 28;
        swprintf(base, MAX_PATH, L"%s\\Partition%d", g_save_dir, n);
    } else {
        LOG("fs: unknown object path '%s'", in);
        return XSTATUS_OBJECT_PATH_NOT_FOUND;
    }
    while (*rest == '\\') rest++;
    *is_root = (*rest == 0);
    wchar_t wrest[600]; MultiByteToWideChar(CP_ACP, 0, rest, -1, wrest, 600);
    size_t L = wcslen(wrest); while (L && (wrest[L - 1] == L'\\' || wrest[L - 1] == L'.')) { if (wrest[L - 1] == L'.' && (L < 2 || wrest[L - 2] != L'\\')) break; wrest[--L] = 0; }
    if (*is_root) swprintf(out, cap, L"%s", base); else swprintf(out, cap, L"%s\\%s", base, wrest);
    return XSTATUS_SUCCESS;
}

static XNTSTATUS oa_path(XOBJECT_ATTRIBUTES *oa, wchar_t *out, int *is_root, int *ro) {
    char name[600]; astr(oa->ObjectName, name, sizeof(name));
    if (oa->RootDirectory && oa->RootDirectory != (HANDLE)-3 && oa->RootDirectory != (HANDLE)-4) {
        FileEnt *r = fe_get(oa->RootDirectory);
        if (!r) return XSTATUS_INVALID_HANDLE;
        *ro = r->readonly; *is_root = 0;
        wchar_t w[600]; MultiByteToWideChar(CP_ACP, 0, name, -1, w, 600);
        if (w[0]) swprintf(out, MAX_PATH, L"%s\\%s", r->path, w[0] == L'\\' ? w + 1 : w); else wcscpy(out, r->path);
        return XSTATUS_SUCCESS;
    }
    return resolve(name, out, MAX_PATH, is_root, ro);
}

static XNTSTATUS win_err(DWORD e) {
    switch (e) {
    case ERROR_FILE_NOT_FOUND: return XSTATUS_OBJECT_NAME_NOT_FOUND;
    case ERROR_PATH_NOT_FOUND: return XSTATUS_OBJECT_PATH_NOT_FOUND;
    case ERROR_FILE_EXISTS: case ERROR_ALREADY_EXISTS: return XSTATUS_OBJECT_NAME_COLLISION;
    case ERROR_ACCESS_DENIED: return XSTATUS_ACCESS_DENIED;
    case ERROR_DISK_FULL: return XSTATUS_DISK_FULL;
    case ERROR_DIR_NOT_EMPTY: return XSTATUS_DIRECTORY_NOT_EMPTY;
    case ERROR_HANDLE_EOF: return XSTATUS_END_OF_FILE;
    default: return XSTATUS_UNSUCCESSFUL;
    }
}

static XNTSTATUS create_common(HANDLE *out, ULONG access, XOBJECT_ATTRIBUTES *oa, XIO_STATUS_BLOCK *iosb, ULONG attrs, ULONG disp, ULONG opts) {
    wchar_t path[MAX_PATH]; int is_root = 0, ro = 0;
    char dbg[400]; astr(oa->ObjectName, dbg, sizeof(dbg));
    XNTSTATUS st = oa_path(oa, path, &is_root, &ro);
    if (st) { iosb->Status = st; return st; }
    DWORD fa = GetFileAttributesW(path);
    int exists = fa != INVALID_FILE_ATTRIBUTES, isdir = exists && (fa & FILE_ATTRIBUTE_DIRECTORY);
    int want_dir = (opts & 0x1) != 0, want_file = (opts & 0x40) != 0;
    ULONG info = 1; /* FILE_OPENED */
    if (exists && isdir && want_file) { iosb->Status = XSTATUS_FILE_IS_A_DIRECTORY; return XSTATUS_FILE_IS_A_DIRECTORY; }
    if (exists && !isdir && want_dir) { iosb->Status = XSTATUS_NOT_A_DIRECTORY; return XSTATUS_NOT_A_DIRECTORY; }
    if (exists && disp == 2 /* FILE_CREATE */) { iosb->Status = XSTATUS_OBJECT_NAME_COLLISION; return XSTATUS_OBJECT_NAME_COLLISION; }
    if (!exists && (disp == 1 || disp == 4) /* OPEN, OVERWRITE */) {
        wchar_t parent[MAX_PATH]; wcscpy(parent, path); wchar_t *s = wcsrchr(parent, L'\\'); if (s) *s = 0;
        st = (GetFileAttributesW(parent) == INVALID_FILE_ATTRIBUTES) ? XSTATUS_OBJECT_PATH_NOT_FOUND : XSTATUS_OBJECT_NAME_NOT_FOUND;
        iosb->Status = st; return st;
    }
    HANDLE h;
    if (isdir || want_dir || is_root) {
        if (!exists) {
            if (ro) { iosb->Status = XSTATUS_ACCESS_DENIED; return XSTATUS_ACCESS_DENIED; }
            if (!CreateDirectoryW(path, NULL)) { st = win_err(GetLastError()); iosb->Status = st; return st; }
            info = 2;
        }
        h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        isdir = 1;
    } else {
        DWORD cd; int write = !ro && (access & (0x40000000 | 0x2 | 0x4 | 0x10000000 | 0x100 | 0x10000));
        if (ro && disp != 1 && disp != 3) { iosb->Status = XSTATUS_ACCESS_DENIED; return XSTATUS_ACCESS_DENIED; }
        switch (disp) {
        case 0: cd = CREATE_ALWAYS; info = exists ? 0 : 2; break;
        case 1: cd = OPEN_EXISTING; break;
        case 2: cd = CREATE_NEW; info = 2; break;
        case 3: cd = OPEN_ALWAYS; info = exists ? 1 : 2; break;
        case 4: cd = TRUNCATE_EXISTING; info = 3; write = 1; break;
        default: cd = CREATE_ALWAYS; info = exists ? 3 : 2; write = 1; break;
        }
        if (ro) write = 0;
        if (cd != OPEN_EXISTING && !ro) write = 1;
        h = CreateFileW(path, GENERIC_READ | (write ? GENERIC_WRITE | DELETE : 0), FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        NULL, cd, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    if (h == INVALID_HANDLE_VALUE) { st = win_err(GetLastError()); LOG("open fail '%s' -> %ls (%lX)", dbg, path, st); iosb->Status = st; return st; }
    FileEnt *e = (FileEnt *)calloc(1, sizeof(*e));
    e->h = h; wcscpy(e->path, path); e->is_dir = isdir; e->readonly = ro; e->del_on_close = (opts & 0x1000) != 0;
    fe_add(e);
    *out = h; iosb->Status = XSTATUS_SUCCESS; iosb->Information = info;
    if (g_verbose) LOG("open '%s' -> h=%p%s", dbg, h, isdir ? " [dir]" : "");
    return XSTATUS_SUCCESS;
}

K(XNTSTATUS) NtCreateFile(HANDLE *h, ULONG access, XOBJECT_ATTRIBUTES *oa, XIO_STATUS_BLOCK *iosb, LARGE_INTEGER *alloc, ULONG attrs, ULONG share, ULONG disp, ULONG opts) {
    return create_common(h, access, oa, iosb, attrs, disp, opts);
}
K(XNTSTATUS) NtOpenFile(HANDLE *h, ULONG access, XOBJECT_ATTRIBUTES *oa, XIO_STATUS_BLOCK *iosb, ULONG share, ULONG opts) {
    return create_common(h, access, oa, iosb, 0, 1, opts);
}

XNTSTATUS fs_close_special(HANDLE h) {
    uint32_t v = (uint32_t)(uintptr_t)h;
    if (v >= SPECIAL_BASE && v < SPECIAL_BASE + 64 * 4) return XSTATUS_SUCCESS;
    FileEnt *e = fe_get(h);
    if (!e) return XSTATUS_INVALID_HANDLE;
    if (e->find && e->find != INVALID_HANDLE_VALUE) FindClose(e->find);
    CloseHandle(h);
    if (e->del_on_close) { if (e->is_dir) RemoveDirectoryW(e->path); else DeleteFileW(e->path); }
    fe_remove(e); free(e);
    return XSTATUS_SUCCESS;
}

typedef struct { XIO_APC_ROUTINE r; void *ctx; XIO_STATUS_BLOCK *iosb; } ApcPack;
static void CALLBACK apc_tramp(ULONG_PTR p) { ApcPack *a = (ApcPack *)p; a->r(a->ctx, a->iosb, 0); free(a); }
static void complete_io(HANDLE ev, XIO_APC_ROUTINE apc, void *ctx, XIO_STATUS_BLOCK *iosb) {
    if (ev) SetEvent(ev);
    if (apc) { ApcPack *a = (ApcPack *)malloc(sizeof(*a)); a->r = apc; a->ctx = ctx; a->iosb = iosb; QueueUserAPC(apc_tramp, GetCurrentThread(), (ULONG_PTR)a); }
}

/* Overlapped wavebank reads complete asynchronously, as DVD reads do on the Xbox. XACT's streaming code
 * expects that: when a whole wave fits in one read and that read had already completed on return, XACT
 * never submitted the packet (the stream started empty and was ended -> e.g. most of Cooper's attack grunts
 * were silent). The data is read at once; only the completion (IO_STATUS_BLOCK.Status) is published ~1 ms later. */
typedef struct { XIO_STATUS_BLOCK *iosb; XNTSTATUS st; HANDLE file; LONGLONG due; } PendIo;
static PendIo g_pend[256]; static int g_npend; static CRITICAL_SECTION g_pend_cs; static HANDLE g_pend_ev, g_pend_done;
static LONGLONG pend_now(void) { static LARGE_INTEGER f; LARGE_INTEGER c; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return c.QuadPart * 1000000 / f.QuadPart; }
static DWORD WINAPI pend_thread(void *u) {
    for (;;) {
        DWORD wait = INFINITE;
        EnterCriticalSection(&g_pend_cs);
        LONGLONG now = pend_now(); int done = 0;
        for (int i = 0; i < g_npend; ) {
            if (g_pend[i].due <= now) { MemoryBarrier(); g_pend[i].iosb->Status = g_pend[i].st; g_pend[i] = g_pend[--g_npend]; done = 1; }
            else { LONGLONG ms = (g_pend[i].due - now + 999) / 1000; if ((DWORD)ms < wait) wait = (DWORD)ms; i++; }
        }
        LeaveCriticalSection(&g_pend_cs);
        if (done) SetEvent(g_pend_done);
        WaitForSingleObject(g_pend_ev, wait);
    }
}
static int pend_io(HANDLE h, XIO_STATUS_BLOCK *iosb, XNTSTATUS st) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT; BOOL pend;
    if (InitOnceBeginInitialize(&once, 0, &pend, NULL) && pend) {
        InitializeCriticalSection(&g_pend_cs); g_pend_ev = CreateEventW(NULL, FALSE, FALSE, NULL); g_pend_done = CreateEventW(NULL, TRUE, FALSE, NULL);
        CloseHandle(CreateThread(NULL, 0, pend_thread, NULL, 0, NULL)); InitOnceComplete(&once, 0, NULL);
    }
    EnterCriticalSection(&g_pend_cs);
    int ok = g_npend < 256;
    if (ok) { iosb->Status = XSTATUS_PENDING; g_pend[g_npend].iosb = iosb; g_pend[g_npend].st = st; g_pend[g_npend].file = h; g_pend[g_npend].due = pend_now() + 1000; g_npend++; }
    LeaveCriticalSection(&g_pend_cs);
    if (ok) SetEvent(g_pend_ev);
    return ok;
}
/* waits on a file handle (GetOverlappedResult without an event) must not return before its reads complete */
int fs_file_busy(HANDLE h, DWORD timeout_ms) {
    if (!g_pend_ev) return 0;
    DWORD t0 = GetTickCount();
    for (;;) {
        int busy = 0;
        EnterCriticalSection(&g_pend_cs);
        for (int i = 0; i < g_npend; i++) if (g_pend[i].file == h) { busy = 1; break; }
        if (busy) ResetEvent(g_pend_done);
        LeaveCriticalSection(&g_pend_cs);
        if (!busy) return 0;
        if (timeout_ms != INFINITE && GetTickCount() - t0 >= timeout_ms) return 1;
        WaitForSingleObject(g_pend_done, 2);
    }
}

K(XNTSTATUS) NtReadFile(HANDLE h, HANDLE ev, XIO_APC_ROUTINE apc, void *ctx, XIO_STATUS_BLOCK *iosb, void *buf, ULONG len, LARGE_INTEGER *off) {
    OVERLAPPED ov = { 0 }; DWORD got = 0; BOOL ok;
    if (off && !(off->HighPart == -1 && (off->LowPart == 0xFFFFFFFE || off->LowPart == 0xFFFFFFFF))) {
        ov.Offset = off->LowPart; ov.OffsetHigh = off->HighPart;
        ok = ReadFile(h, buf, len, &got, &ov);
        if (ok) { LARGE_INTEGER np; np.QuadPart = off->QuadPart + got; SetFilePointerEx(h, np, NULL, FILE_BEGIN); }
    } else ok = ReadFile(h, buf, len, &got, NULL);
    { FileEnt *fe = fe_get(h); static int nw; if (fe && wcsstr(fe->path, L"xwavebank") && (nw++ < 40 || ini_int(L"debug", L"log_wavereads", 0))) LOG("read wavebank %ls off=%lld len=%lu buf=%p ev=%p apc=%p ctx=%p got=%lu ok=%d", wcsrchr(fe->path, L'\\'), off ? off->QuadPart : -1LL, len, buf, ev, apc, ctx, got, ok); }
    { FileEnt *fe = fe_get(h); static int nl; if (fe && wcsstr(fe->path, L"\\font\\") && nl++ < 60) LOG("read font %ls off=%lld len=%lu buf=%p got=%lu", wcsrchr(fe->path, L'\\'), off ? off->QuadPart : -1LL, len, buf, got); }
    XNTSTATUS st = XSTATUS_SUCCESS;
    if (!ok) st = GetLastError() == ERROR_HANDLE_EOF ? XSTATUS_END_OF_FILE : win_err(GetLastError());
    else if (got == 0 && len) st = XSTATUS_END_OF_FILE;
    if (!ev && !apc && ctx && off && st == XSTATUS_SUCCESS) {
        FileEnt *fe = fe_get(h);
        if (fe && wcsstr(fe->path, L"xwavebank")) { iosb->Information = got; if (pend_io(h, iosb, st)) return XSTATUS_PENDING; }
    }
    iosb->Status = st; iosb->Information = got;
    complete_io(ev, apc, ctx, iosb);
    return st;
}
K(XNTSTATUS) NtWriteFile(HANDLE h, HANDLE ev, XIO_APC_ROUTINE apc, void *ctx, XIO_STATUS_BLOCK *iosb, void *buf, ULONG len, LARGE_INTEGER *off) {
    OVERLAPPED ov = { 0 }; DWORD put = 0; BOOL ok;
    if (off && !(off->HighPart == -1 && (off->LowPart == 0xFFFFFFFE || off->LowPart == 0xFFFFFFFF))) {
        ov.Offset = off->LowPart; ov.OffsetHigh = off->HighPart;
        ok = WriteFile(h, buf, len, &put, &ov);
        if (ok) { LARGE_INTEGER np; np.QuadPart = off->QuadPart + put; SetFilePointerEx(h, np, NULL, FILE_BEGIN); }
    } else if (off && off->LowPart == 0xFFFFFFFF) { LARGE_INTEGER z = { 0 }; SetFilePointerEx(h, z, NULL, FILE_END); ok = WriteFile(h, buf, len, &put, NULL); }
    else ok = WriteFile(h, buf, len, &put, NULL);
    XNTSTATUS st = ok ? XSTATUS_SUCCESS : win_err(GetLastError());
    iosb->Status = st; iosb->Information = put;
    complete_io(ev, apc, ctx, iosb);
    return st;
}
K(XNTSTATUS) NtFlushBuffersFile(HANDLE h, XIO_STATUS_BLOCK *iosb) { FlushFileBuffers(h); iosb->Status = 0; iosb->Information = 0; return 0; }

static void ft_li(FILETIME f, LARGE_INTEGER *o) { o->LowPart = f.dwLowDateTime; o->HighPart = f.dwHighDateTime; }

K(XNTSTATUS) NtQueryInformationFile(HANDLE h, XIO_STATUS_BLOCK *iosb, void *out, ULONG len, ULONG cls) {
    BY_HANDLE_FILE_INFORMATION bi; memset(out, 0, len);
    FileEnt *e = fe_get(h);
    if (!GetFileInformationByHandle(h, &bi)) { iosb->Status = XSTATUS_INVALID_HANDLE; return XSTATUS_INVALID_HANDLE; }
    LARGE_INTEGER size; size.LowPart = bi.nFileSizeLow; size.HighPart = bi.nFileSizeHigh;
    LARGE_INTEGER allocsz; allocsz.QuadPart = (size.QuadPart + 0x3FFF) & ~0x3FFFLL;
    ULONG attrs = bi.dwFileAttributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_ARCHIVE);
    if (!attrs) attrs = FILE_ATTRIBUTE_NORMAL;
    uint8_t *o = (uint8_t *)out; ULONG info = 0;
    switch (cls) {
    case 4: /* FileBasicInformation */
        ft_li(bi.ftCreationTime, (LARGE_INTEGER *)o); ft_li(bi.ftLastAccessTime, (LARGE_INTEGER *)(o + 8));
        ft_li(bi.ftLastWriteTime, (LARGE_INTEGER *)(o + 16)); ft_li(bi.ftLastWriteTime, (LARGE_INTEGER *)(o + 24));
        *(ULONG *)(o + 32) = attrs; info = 40; break;
    case 5: /* FileStandardInformation */
        *(LARGE_INTEGER *)o = allocsz; *(LARGE_INTEGER *)(o + 8) = size; *(ULONG *)(o + 16) = 1;
        o[20] = 0; o[21] = (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0; info = 24; break;
    case 6: *(ULONG *)o = bi.nFileIndexLow; *(ULONG *)(o + 4) = bi.nFileIndexHigh; info = 8; break;
    case 14: { /* FilePositionInformation */
        LARGE_INTEGER z = { 0 }, cur; SetFilePointerEx(h, z, &cur, FILE_CURRENT); *(LARGE_INTEGER *)o = cur; info = 8; break; }
    case 16: info = 4; break;
    case 17: *(ULONG *)o = 0; info = 4; break;
    case 34: /* FileNetworkOpenInformation */
        ft_li(bi.ftCreationTime, (LARGE_INTEGER *)o); ft_li(bi.ftLastAccessTime, (LARGE_INTEGER *)(o + 8));
        ft_li(bi.ftLastWriteTime, (LARGE_INTEGER *)(o + 16)); ft_li(bi.ftLastWriteTime, (LARGE_INTEGER *)(o + 24));
        *(LARGE_INTEGER *)(o + 32) = allocsz; *(LARGE_INTEGER *)(o + 40) = size; *(ULONG *)(o + 48) = attrs; info = 56; break;
    default:
        LOG("NtQueryInformationFile class %lu unsupported", cls);
        iosb->Status = XSTATUS_INVALID_PARAMETER; return XSTATUS_INVALID_PARAMETER;
    }
    (void)e;
    iosb->Status = 0; iosb->Information = info; return 0;
}

K(XNTSTATUS) NtSetInformationFile(HANDLE h, XIO_STATUS_BLOCK *iosb, void *in, ULONG len, ULONG cls) {
    uint8_t *p = (uint8_t *)in; FileEnt *e = fe_get(h);
    XNTSTATUS st = 0;
    switch (cls) {
    case 4: break; /* basic info: timestamps/attributes - ignored */
    case 10: { /* FileRenameInformation: BOOLEAN Replace; HANDLE Root; OBJECT_STRING Name */
        XOBJECT_ATTRIBUTES oa = { *(HANDLE *)(p + 4), (XANSI_STRING *)(p + 8), 0 };
        wchar_t np[MAX_PATH]; int root, ro;
        st = oa_path(&oa, np, &root, &ro);
        if (!st && e) { if (!MoveFileExW(e->path, np, p[0] ? MOVEFILE_REPLACE_EXISTING : 0)) st = win_err(GetLastError()); else wcscpy(e->path, np); }
        break; }
    case 13: if (e) e->del_on_close = p[0] != 0; break;
    case 14: if (!SetFilePointerEx(h, *(LARGE_INTEGER *)p, NULL, FILE_BEGIN)) st = XSTATUS_INVALID_PARAMETER; break;
    case 19: break;
    case 20: { LARGE_INTEGER cur, z = { 0 }; SetFilePointerEx(h, z, &cur, FILE_CURRENT);
        SetFilePointerEx(h, *(LARGE_INTEGER *)p, NULL, FILE_BEGIN); if (!SetEndOfFile(h)) st = win_err(GetLastError());
        SetFilePointerEx(h, cur, NULL, FILE_BEGIN); break; }
    default: LOG("NtSetInformationFile class %lu unsupported", cls); st = XSTATUS_INVALID_PARAMETER;
    }
    iosb->Status = st; iosb->Information = 0; return st;
}

K(XNTSTATUS) NtQueryVolumeInformationFile(HANDLE h, XIO_STATUS_BLOCK *iosb, void *out, ULONG len, ULONG cls) {
    uint8_t *o = (uint8_t *)out; memset(out, 0, len); ULONG info = 0;
    switch (cls) {
    case 1: /* FileFsVolumeInformation */
        *(ULONG *)(o + 8) = 0x47484F55; *(ULONG *)(o + 12) = 0; info = 18; break;
    case 3: /* FileFsSizeInformation */
        ((LARGE_INTEGER *)o)[0].QuadPart = 0x40000; ((LARGE_INTEGER *)o)[1].QuadPart = 0x30000;
        *(ULONG *)(o + 16) = 32; *(ULONG *)(o + 20) = 512; info = 24; break;
    case 7: /* FileFsFullSizeInformation */
        ((LARGE_INTEGER *)o)[0].QuadPart = 0x40000; ((LARGE_INTEGER *)o)[1].QuadPart = 0x30000; ((LARGE_INTEGER *)o)[2].QuadPart = 0x30000;
        *(ULONG *)(o + 24) = 32; *(ULONG *)(o + 28) = 512; info = 32; break;
    case 4: /* FileFsDeviceInformation */ *(ULONG *)o = 7; info = 8; break;
    case 5: /* FileFsAttributeInformation (OCHAR name) */
        *(ULONG *)o = 0x2; *(ULONG *)(o + 4) = 42; *(ULONG *)(o + 8) = 4; if (len >= 16) memcpy(o + 12, "FATX", 4); info = 16; break;
    default: LOG("NtQueryVolumeInformationFile class %lu", cls); iosb->Status = XSTATUS_INVALID_PARAMETER; return XSTATUS_INVALID_PARAMETER;
    }
    iosb->Status = 0; iosb->Information = info; return 0;
}

K(XNTSTATUS) NtQueryDirectoryFile(HANDLE h, HANDLE ev, XIO_APC_ROUTINE apc, void *ctx, XIO_STATUS_BLOCK *iosb, void *out, ULONG len, ULONG cls, XANSI_STRING *mask, BOOLEAN restart) {
    FileEnt *e = fe_get(h);
    if (!e || !e->is_dir) { iosb->Status = XSTATUS_INVALID_HANDLE; return XSTATUS_INVALID_HANDLE; }
    WIN32_FIND_DATAW fd; int have = 0;
    if (restart || !e->find) {
        if (e->find && e->find != INVALID_HANDLE_VALUE) FindClose(e->find);
        char m[260] = "*"; if (mask && mask->Length) astr(mask, m, sizeof(m));
        wchar_t pat[MAX_PATH], wm[260]; MultiByteToWideChar(CP_ACP, 0, m, -1, wm, 260);
        swprintf(pat, MAX_PATH, L"%s\\%s", e->path, wm);
        e->find = FindFirstFileW(pat, &fd); e->find_done = 0;
        if (e->find == INVALID_HANDLE_VALUE) { iosb->Status = XSTATUS_NO_SUCH_FILE; return XSTATUS_NO_SUCH_FILE; }
        have = 1;
    }
    for (;;) {
        if (!have) { if (e->find == INVALID_HANDLE_VALUE || !FindNextFileW(e->find, &fd)) { iosb->Status = XSTATUS_NO_MORE_FILES; return XSTATUS_NO_MORE_FILES; } }
        have = 0;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        break;
    }
    char name[260]; int nl = WideCharToMultiByte(CP_ACP, 0, fd.cFileName, -1, name, 260, NULL, NULL) - 1;
    uint8_t *o = (uint8_t *)out; memset(o, 0, len < 0x48 ? len : 0x48);
    ULONG need = 0x40 + nl;
    if (len < 0x40) { iosb->Status = XSTATUS_BUFFER_TOO_SMALL; return XSTATUS_BUFFER_TOO_SMALL; }
    ft_li(fd.ftCreationTime, (LARGE_INTEGER *)(o + 8)); ft_li(fd.ftLastAccessTime, (LARGE_INTEGER *)(o + 16));
    ft_li(fd.ftLastWriteTime, (LARGE_INTEGER *)(o + 24)); ft_li(fd.ftLastWriteTime, (LARGE_INTEGER *)(o + 32));
    ((LARGE_INTEGER *)(o + 40))->LowPart = fd.nFileSizeLow; ((LARGE_INTEGER *)(o + 40))->HighPart = fd.nFileSizeHigh;
    ((LARGE_INTEGER *)(o + 48))->QuadPart = ((((LONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow) + 0x3FFF) & ~0x3FFFLL;
    *(ULONG *)(o + 56) = (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN)) ? (fd.dwFileAttributes & 0x13) : FILE_ATTRIBUTE_NORMAL;
    ULONG copy = nl; if (0x40 + copy > len) copy = len - 0x40;
    *(ULONG *)(o + 60) = copy; memcpy(o + 64, name, copy);
    iosb->Status = 0; iosb->Information = need;
    complete_io(ev, apc, ctx, iosb);
    return 0;
}

K(XNTSTATUS) NtQueryFullAttributesFile(XOBJECT_ATTRIBUTES *oa, void *out) {
    wchar_t path[MAX_PATH]; int root, ro;
    XNTSTATUS st = oa_path(oa, path, &root, &ro); if (st) return st;
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &a)) return win_err(GetLastError());
    uint8_t *o = (uint8_t *)out; memset(o, 0, 56);
    ft_li(a.ftCreationTime, (LARGE_INTEGER *)o); ft_li(a.ftLastAccessTime, (LARGE_INTEGER *)(o + 8));
    ft_li(a.ftLastWriteTime, (LARGE_INTEGER *)(o + 16)); ft_li(a.ftLastWriteTime, (LARGE_INTEGER *)(o + 24));
    LONGLONG sz = ((LONGLONG)a.nFileSizeHigh << 32) | a.nFileSizeLow;
    ((LARGE_INTEGER *)(o + 32))->QuadPart = (sz + 0x3FFF) & ~0x3FFFLL; ((LARGE_INTEGER *)(o + 40))->QuadPart = sz;
    *(ULONG *)(o + 48) = (a.dwFileAttributes & 0x13) ? (a.dwFileAttributes & 0x13) : FILE_ATTRIBUTE_NORMAL;
    return 0;
}

K(XNTSTATUS) NtDeviceIoControlFile(HANDLE h, HANDLE ev, XIO_APC_ROUTINE apc, void *ctx, XIO_STATUS_BLOCK *iosb, ULONG code, void *in, ULONG inl, void *out, ULONG outl) {
    uint8_t *o = (uint8_t *)out; if (o && outl) memset(o, 0, outl);
    ULONG info = 0;
    switch (code) {
    case 0x70000: case 0x2404C: /* IOCTL_DISK/CDROM_GET_DRIVE_GEOMETRY */
        if (outl >= 24) { ((LARGE_INTEGER *)o)->QuadPart = 1000; *(ULONG *)(o + 8) = 12; *(ULONG *)(o + 12) = 255; *(ULONG *)(o + 16) = 63;
            *(ULONG *)(o + 20) = code == 0x2404C ? 2048 : 512; info = 24; } break;
    case 0x74004: /* IOCTL_DISK_GET_PARTITION_INFO */
        if (outl >= 32) { ((LARGE_INTEGER *)o)->QuadPart = 0x80000; ((LARGE_INTEGER *)(o + 8))->QuadPart = 0x20000000; *(ULONG *)(o + 20) = 1; o[24] = 0x0B; o[26] = 1; info = 32; } break;
    default: if (g_verbose) LOG("NtDeviceIoControlFile code %08lX", code); break;
    }
    iosb->Status = 0; iosb->Information = info;
    complete_io(ev, apc, ctx, iosb);
    return 0;
}
K(XNTSTATUS) NtFsControlFile(HANDLE h, HANDLE ev, XIO_APC_ROUTINE apc, void *ctx, XIO_STATUS_BLOCK *iosb, ULONG code, void *in, ULONG inl, void *out, ULONG outl) {
    if (out && outl) memset(out, 0, outl);
    iosb->Status = 0; iosb->Information = 0;
    complete_io(ev, apc, ctx, iosb);
    return 0;
}

K(XNTSTATUS) NtOpenSymbolicLinkObject(HANDLE *h, XOBJECT_ATTRIBUTES *oa) {
    char l[64]; astr(oa->ObjectName, l, sizeof(l));
    EnterCriticalSection(&g_fs_cs);
    int idx = -1; for (int i = 0; i < g_nlinks; i++) if (!_stricmp(g_links[i].link, l)) idx = i;
    LeaveCriticalSection(&g_fs_cs);
    if (idx < 0) return XSTATUS_OBJECT_NAME_NOT_FOUND;
    *h = (HANDLE)(uintptr_t)(SPECIAL_BASE + idx * 4);
    return 0;
}
K(XNTSTATUS) NtQuerySymbolicLinkObject(HANDLE h, XANSI_STRING *target, ULONG *retlen) {
    int idx = (int)(((uint32_t)(uintptr_t)h - SPECIAL_BASE) / 4);
    if (idx < 0 || idx >= g_nlinks) return XSTATUS_INVALID_HANDLE;
    size_t n = strlen(g_links[idx].target);
    if (retlen) *retlen = (ULONG)n;
    if (target->MaximumLength < n) return XSTATUS_BUFFER_TOO_SMALL;
    memcpy(target->Buffer, g_links[idx].target, n); target->Length = (USHORT)n;
    return 0;
}

void *kfile_lookup(const char *name) {
#define F(n) if (!strcmp(name, #n)) return (void *)n;
    F(NtCreateFile) F(NtOpenFile) F(NtReadFile) F(NtWriteFile) F(NtFlushBuffersFile) F(NtQueryInformationFile) F(NtSetInformationFile)
    F(NtQueryVolumeInformationFile) F(NtQueryDirectoryFile) F(NtQueryFullAttributesFile) F(NtDeviceIoControlFile) F(NtFsControlFile)
    F(NtOpenSymbolicLinkObject) F(NtQuerySymbolicLinkObject)
#undef F
    return NULL;
}
XNTSTATUS fs_translate(const XANSI_STRING *name, HANDLE root, wchar_t *out, size_t cap, int *is_root) {
    char n[600]; astr(name, n, sizeof(n)); int ro; return resolve(n, out, cap, is_root, &ro);
}
