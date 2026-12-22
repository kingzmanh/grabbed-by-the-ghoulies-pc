/* Shared declarations for the runtime (Xbox kernel + library replacements). */
#pragma once
#include "../game_config.h"
#define GAME_INI GAME_NAME L".ini"
#include <windows.h>
#include <mmsystem.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef LONG XNTSTATUS;
#define XSTATUS_SUCCESS               ((XNTSTATUS)0x00000000)
#define XSTATUS_PENDING               ((XNTSTATUS)0x00000103)
#define XSTATUS_TIMEOUT               ((XNTSTATUS)0x00000102)
#define XSTATUS_USER_APC              ((XNTSTATUS)0x000000C0)
#define XSTATUS_ALERTED               ((XNTSTATUS)0x00000101)
#define XSTATUS_ABANDONED             ((XNTSTATUS)0x00000080)
#define XSTATUS_NO_MORE_FILES         ((XNTSTATUS)0x80000006)
#define XSTATUS_BUFFER_OVERFLOW       ((XNTSTATUS)0x80000005)
#define XSTATUS_UNSUCCESSFUL          ((XNTSTATUS)0xC0000001)
#define XSTATUS_NOT_IMPLEMENTED       ((XNTSTATUS)0xC0000002)
#define XSTATUS_INVALID_HANDLE        ((XNTSTATUS)0xC0000008)
#define XSTATUS_INVALID_PARAMETER     ((XNTSTATUS)0xC000000D)
#define XSTATUS_NO_SUCH_FILE          ((XNTSTATUS)0xC000000F)
#define XSTATUS_END_OF_FILE           ((XNTSTATUS)0xC0000011)
#define XSTATUS_NO_MEMORY             ((XNTSTATUS)0xC0000017)
#define XSTATUS_ACCESS_DENIED         ((XNTSTATUS)0xC0000022)
#define XSTATUS_BUFFER_TOO_SMALL      ((XNTSTATUS)0xC0000023)
#define XSTATUS_OBJECT_NAME_INVALID   ((XNTSTATUS)0xC0000033)
#define XSTATUS_OBJECT_NAME_NOT_FOUND ((XNTSTATUS)0xC0000034)
#define XSTATUS_OBJECT_NAME_COLLISION ((XNTSTATUS)0xC0000035)
#define XSTATUS_OBJECT_PATH_NOT_FOUND ((XNTSTATUS)0xC000003A)
#define XSTATUS_DISK_FULL             ((XNTSTATUS)0xC000007F)
#define XSTATUS_INVALID_DEVICE_REQUEST ((XNTSTATUS)0xC0000010)
#define XSTATUS_NOT_A_DIRECTORY       ((XNTSTATUS)0xC0000103)
#define XSTATUS_FILE_IS_A_DIRECTORY   ((XNTSTATUS)0xC00000BA)
#define XSTATUS_DIRECTORY_NOT_EMPTY   ((XNTSTATUS)0xC0000101)
#define XSTATUS_CANNOT_DELETE         ((XNTSTATUS)0xC0000121)

/* Xbox kernel uses ANSI object names. */
typedef struct XANSI_STRING { USHORT Length, MaximumLength; char *Buffer; } XANSI_STRING;
typedef struct XOBJECT_ATTRIBUTES { HANDLE RootDirectory; XANSI_STRING *ObjectName; ULONG Attributes; } XOBJECT_ATTRIBUTES;
typedef struct XIO_STATUS_BLOCK { union { XNTSTATUS Status; void *Pointer; }; ULONG_PTR Information; } XIO_STATUS_BLOCK;
typedef VOID (NTAPI *XIO_APC_ROUTINE)(void *ApcContext, XIO_STATUS_BLOCK *Iosb, ULONG Reserved);

typedef struct XLIST_ENTRY { struct XLIST_ENTRY *Flink, *Blink; } XLIST_ENTRY;
typedef struct XDISPATCHER_HEADER { UCHAR Type, Absolute, Size, Inserted; LONG SignalState; XLIST_ENTRY WaitListHead; } XDISPATCHER_HEADER;
typedef struct XKEVENT { XDISPATCHER_HEADER Header; } XKEVENT;
typedef struct XKDPC {
    SHORT Type; UCHAR Inserted, Padding; XLIST_ENTRY DpcListEntry;
    void (NTAPI *DeferredRoutine)(struct XKDPC *, void *ctx, void *a1, void *a2);
    void *DeferredContext, *SystemArgument1, *SystemArgument2;
} XKDPC;
typedef struct XKTIMER { XDISPATCHER_HEADER Header; ULARGE_INTEGER DueTime; XLIST_ENTRY TimerListEntry; XKDPC *Dpc; LONG Period; } XKTIMER;

/* ---- logging ---- */
void log_init(const wchar_t *path);
void logf_(const char *fmt, ...);
#define LOG(...) logf_(__VA_ARGS__)
__declspec(noreturn) void fatal(const char *fmt, ...);

/* ---- config (GAME_INI next to the exe) ---- */
int ini_int(const wchar_t *section, const wchar_t *key, int def);

/* live display/audio options (window menu); read by the renderer/mixer every frame */
typedef struct {
    volatile LONG scale;     /* internal resolution multiplier 1..6 */
    volatile LONG aspect;    /* 0 = 4:3, 1 = stretch to window, 2 = integer scaling */
    volatile LONG filter;    /* upscale filter: 0 nearest, 1 bilinear, 2 bicubic */
    volatile LONG fxaa;      /* 0/1 */
    volatile LONG sharpen;   /* 0 off, 1..3 strength */
    volatile LONG aniso;     /* 1 = game default, 4, 8, 16 */
    volatile LONG volume;    /* 0..100 */
    volatile LONG show_fps;  /* 0/1 */
    volatile LONG reverb;    /* 0/1: I3DL2 room reverb */
    volatile LONG sfx_boost; /* dB added to effects/voices (22 kHz mono sounds), music untouched */
    volatile LONG stretch43; /* widescreen: stretch the game's 4:3 screens (menus, hint cards) to fill 16:9 */
    volatile LONG widescreen;/* 1 = the game's own 16:9 mode (dashboard "Widescreen" setting); applied at start */
    volatile LONG fps60;     /* 0 = 30 fps (the title's own presentation interval 2), 1 = 60 fps */
} GfxCfg;
extern GfxCfg g_cfg;
void window_set_title_fps(float fps);

/* ---- 60 fps (frame_rate.c) ---- */
void frame_rate_advance(uint32_t vblanks);
void frame_rate_patch_title(void);

/* ---- starting the disc's other program (launch.c) ---- */
#define LAUNCH_PAGE_SIZE 0x1000
typedef struct WindowState { WINDOWPLACEMENT place; LONG fullscreen; } WindowState;
int window_state_get(WindowState *s);
const void *launch_resume_page(void);
const WindowState *launch_resume_window(void);
void launch_other_title(const void *page);

/* ---- paths ---- */
extern wchar_t g_disc_dir[MAX_PATH];   /* extracted disc root (D:) */
extern wchar_t g_save_dir[MAX_PATH];   /* host folder for HDD partitions */
extern wchar_t g_exe_dir[MAX_PATH];

/* ---- XBE ---- */
typedef struct XbeInfo {
    uint32_t base, entry, kthunk, img_size, hdr_size, tls_dir;
    uint8_t *hdr_copy;           /* relocated copy of the XBE header (PE header owns 0x10000) */
    uint32_t hdr_delta;          /* hdr_copy - 0x10000 */
    uint32_t title_id;
} XbeInfo;
extern XbeInfo g_xbe;
int xbe_load(const wchar_t *path);

/* ---- threads / per-thread Xbox context ---- */
typedef struct XThreadCtx {
    uint8_t  kpcr[0x400];        /* fake KPCR: +0x20 Prcb ptr, +0x24 Irql, +0x28 PrcbData (CurrentThread first) */
    uint8_t  kthread[0x400];     /* fake KTHREAD/ETHREAD: +0x28 TlsData, +0x12C UniqueThread */
    HANDLE   handle;
    DWORD    tid;
    uint8_t *stack_mem;
    uint32_t stack_size;
    uint32_t tls_size;
    void    *start_routine, *start_ctx, *system_routine;
    int      priority;
} XThreadCtx;
XThreadCtx *thread_current(void);          /* lazily creates a context for foreign threads */
void thread_init_main(void);
XNTSTATUS thread_create(HANDLE *out_handle, HANDLE *out_tid, uint32_t stack, uint32_t tls_size,
                        void *start, void *ctx, BOOLEAN suspended, void *system_routine);
XThreadCtx *thread_from_handle(HANDLE h);
void thread_run_xbox_entry(void);           /* runs the XBE entry point on a game-style thread; never returns */
void thread_exit(XNTSTATUS status);
void fs_thunks_install(void);

/* ---- kernel ---- */
void kernel_init(void);
void kernel_patch_thunks(void);
extern volatile ULONG g_KeTickCount;
uint32_t mm_phys_to_virt(uint32_t phys);
uint32_t mm_virt_to_phys(uint32_t va);
void *mm_alloc_contiguous(uint32_t size, uint32_t align);
void mm_free_contiguous(void *p);

/* ---- hooks (library replacement) ---- */
typedef struct HookImpl { const char *name; void *fn; } HookImpl;
void hooks_install(void);
void patch_jmp(uint32_t at, void *target);
void patch_bytes(uint32_t at, const void *bytes, size_t n);

/* ---- file system ---- */
void fs_init(void);
XNTSTATUS fs_translate(const XANSI_STRING *name, HANDLE root, wchar_t *out, size_t cap, int *is_device_root);

#define XBOX_PTR(a) ((void *)(uintptr_t)(a))

#ifdef __cplusplus
}
#endif
