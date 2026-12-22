/* XAPI replacements: timing, utility drive, controller input (XInput on PC + keyboard). */
#include "common.h"
#include <xinput.h>
#include <math.h>

extern HWND g_hwnd;

/* Xbox QueryPerformanceCounter is the CPU TSC at 733.33 MHz and titles may assume that rate,
 * so the PC counter is rescaled to it. */
#define XBOX_TSC_HZ 733333333LL
/* the title's own rdtsc instructions read it too where it has any (hooks.c) */
static LARGE_INTEGER g_tsc_f, g_tsc_t0;
void xbox_tsc_init(void) { if (!g_tsc_f.QuadPart) { QueryPerformanceCounter(&g_tsc_t0); QueryPerformanceFrequency(&g_tsc_f); } }
uint64_t xbox_tsc(void) {
    LARGE_INTEGER t; xbox_tsc_init();
    QueryPerformanceCounter(&t);
    LONGLONG d = t.QuadPart - g_tsc_t0.QuadPart;
    return (uint64_t)((d / g_tsc_f.QuadPart) * XBOX_TSC_HZ + (d % g_tsc_f.QuadPart) * XBOX_TSC_HZ / g_tsc_f.QuadPart);
}
static BOOL WINAPI x_QueryPerformanceCounter(LARGE_INTEGER *c) { c->QuadPart = (LONGLONG)xbox_tsc(); return TRUE; }
static BOOL WINAPI x_QueryPerformanceFrequency(LARGE_INTEGER *f) { f->QuadPart = XBOX_TSC_HZ; return TRUE; }

static BOOL WINAPI x_XMountUtilityDrive(BOOL format_clean) {
    XANSI_STRING l = { 6, 7, "\\??\\Z:" }, t = { 28, 29, "\\Device\\Harddisk0\\Partition3" };
    XNTSTATUS fs_symlink_create(const XANSI_STRING *, const XANSI_STRING *);
    fs_symlink_create(&l, &t);
    return TRUE;
}
static BOOL WINAPI x_XFormatUtilityDrive(void) { return TRUE; }
/* XAPI's startup check of the physical disc (SCSI authentication page + signed security block); on failure the title
 * returns to the dashboard before it starts. The PC runs from extracted files and has no Xbox drive. Clean dumps need
 * this: many dumps have the check patched out in default.xbe itself (byte at 0x15106F: 7D -> EB). */
static LONG WINAPI x_XapiVerifyMediaInDrive(void) { return 0; }

static VOID WINAPI x_OutputDebugStringA(const char *s) { LOG("title: %s", s); }

/* ---------- input ---------- */
#define GAMEPAD_TYPE ((uint32_t)ADDR_XAPI_GAMEPAD_TYPE)   /* XAPILIB__g_DeviceType_Gamepad */
typedef struct { WORD wButtons; BYTE bAnalogButtons[8]; SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY; } XB_GAMEPAD;
typedef struct { DWORD dwPacketNumber; XB_GAMEPAD Gamepad; } XB_INPUT_STATE;
static DWORD g_reported, g_packet[4];

typedef struct { WORD buttons; BYTE analog[8]; SHORT lx, ly, rx, ry; } PadState;
void pad_init(void); DWORD pad_connected_mask(void); int pad_get(int port, PadState *out); void pad_rumble(int port, WORD l, WORD r);

static DWORD connected_mask(void) { pad_init(); return pad_connected_mask() | 1; /* port 0 always present (keyboard) */ }
static VOID WINAPI x_XInitDevices(DWORD n, void *types) { pad_init(); }
static DWORD WINAPI x_XGetDevices(void *type) { return (uint32_t)(uintptr_t)type == GAMEPAD_TYPE ? (g_reported = connected_mask()) : 0; }
static BOOL WINAPI x_XGetDeviceChanges(void *type, DWORD *ins, DWORD *rem) {
    if ((uint32_t)(uintptr_t)type != GAMEPAD_TYPE) { *ins = *rem = 0; return FALSE; }
    DWORD now = connected_mask();
    *ins = now & ~g_reported; *rem = g_reported & ~now; g_reported = now;
    return (*ins | *rem) != 0;
}
static HANDLE WINAPI x_XInputOpen(void *type, DWORD port, DWORD slot, void *poll) {
    if ((uint32_t)(uintptr_t)type != GAMEPAD_TYPE || port > 3) return NULL;
    return (HANDLE)(uintptr_t)(0x100 + port);
}
static VOID WINAPI x_XInputClose(HANDLE h) {}

static int key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
static SHORT axis(int neg, int pos) { return (SHORT)((pos ? 32767 : 0) - (neg ? 32767 : 0)); }

void fpu_probe(const char *where);
static DWORD WINAPI x_XInputGetState(HANDLE h, XB_INPUT_STATE *st) {
    fpu_probe("XInputGetState");
    DWORD port = (DWORD)(uintptr_t)h - 0x100;
    if (port > 3) return ERROR_DEVICE_NOT_CONNECTED;
    XB_GAMEPAD g; memset(&g, 0, sizeof(g));
    PadState ps;
    static int hidden = -1; if (hidden < 0) hidden = ini_int(L"debug", L"hidden", 0) && !ini_int(L"debug", L"pad", 0);   /* a hidden test copy leaves the real pad to whatever is being played */
    if (!hidden && pad_get((int)port, &ps)) {
        g.wButtons = ps.buttons; memcpy(g.bAnalogButtons, ps.analog, 8);
        g.sThumbLX = ps.lx; g.sThumbLY = ps.ly; g.sThumbRX = ps.rx; g.sThumbRY = ps.ry;
    }
    if (0) { XINPUT_STATE s;
        WORD b = s.Gamepad.wButtons;
        if (b & XINPUT_GAMEPAD_DPAD_UP) g.wButtons |= 1;
        if (b & XINPUT_GAMEPAD_DPAD_DOWN) g.wButtons |= 2;
        if (b & XINPUT_GAMEPAD_DPAD_LEFT) g.wButtons |= 4;
        if (b & XINPUT_GAMEPAD_DPAD_RIGHT) g.wButtons |= 8;
        if (b & XINPUT_GAMEPAD_START) g.wButtons |= 0x10;
        if (b & XINPUT_GAMEPAD_BACK) g.wButtons |= 0x20;
        if (b & XINPUT_GAMEPAD_LEFT_THUMB) g.wButtons |= 0x40;
        if (b & XINPUT_GAMEPAD_RIGHT_THUMB) g.wButtons |= 0x80;
        g.bAnalogButtons[0] = (b & XINPUT_GAMEPAD_A) ? 255 : 0;
        g.bAnalogButtons[1] = (b & XINPUT_GAMEPAD_B) ? 255 : 0;
        g.bAnalogButtons[2] = (b & XINPUT_GAMEPAD_X) ? 255 : 0;
        g.bAnalogButtons[3] = (b & XINPUT_GAMEPAD_Y) ? 255 : 0;
        g.bAnalogButtons[4] = (b & XINPUT_GAMEPAD_RIGHT_SHOULDER) ? 255 : 0;   /* BLACK */
        g.bAnalogButtons[5] = (b & XINPUT_GAMEPAD_LEFT_SHOULDER) ? 255 : 0;    /* WHITE */
        g.bAnalogButtons[6] = s.Gamepad.bLeftTrigger;
        g.bAnalogButtons[7] = s.Gamepad.bRightTrigger;
        g.sThumbLX = s.Gamepad.sThumbLX; g.sThumbLY = s.Gamepad.sThumbLY;
        g.sThumbRX = s.Gamepad.sThumbRX; g.sThumbRY = s.Gamepad.sThumbRY;
    }
    if (port == 0 && g_hwnd && GetForegroundWindow() == g_hwnd) {
        if (key(VK_UP)) g.wButtons |= 1; if (key(VK_DOWN)) g.wButtons |= 2;
        if (key(VK_LEFT)) g.wButtons |= 4; if (key(VK_RIGHT)) g.wButtons |= 8;
        if (key(VK_RETURN)) g.wButtons |= 0x10; if (key(VK_ESCAPE) || key(VK_BACK)) g.wButtons |= 0x20;
        if (key(VK_SPACE) || key('J')) g.bAnalogButtons[0] = 255;
        if (key('K')) g.bAnalogButtons[1] = 255;
        if (key('U')) g.bAnalogButtons[2] = 255;
        if (key('I')) g.bAnalogButtons[3] = 255;
        if (key('O')) g.bAnalogButtons[4] = 255;
        if (key('P')) g.bAnalogButtons[5] = 255;
        if (key('Q')) g.bAnalogButtons[6] = 255;
        if (key('E')) g.bAnalogButtons[7] = 255;
        SHORT lx = axis(key('A'), key('D')), ly = axis(key('S'), key('W'));
        if (lx) g.sThumbLX = lx; if (ly) g.sThumbLY = ly;
        SHORT rx = axis(key(VK_NUMPAD4), key(VK_NUMPAD6)), ry = axis(key(VK_NUMPAD2), key(VK_NUMPAD8));
        if (rx) g.sThumbRX = rx; if (ry) g.sThumbRY = ry;
    }
    /* debug: [debug] autopress=1 taps START then A every few seconds (for unattended testing) */
    static int autop = -1;
    if (autop < 0) autop = ini_int(L"debug", L"autopress", 0);
    if (autop && port == 0) {
        static DWORD t0; if (!t0) t0 = GetTickCount();
        DWORD ms = GetTickCount() - t0, t = ms / 100;
        /* [debug] idle_from / bot_from = seconds after which the taps stop / the wandering bot starts (0 = off) */
        static DWORD idle_from, bot_from = ~0u;
        if (bot_from == ~0u) { idle_from = ini_int(L"debug", L"idle_from", 0) * 1000u; bot_from = ini_int(L"debug", L"bot_from", 0) * 1000u; }
        if (idle_from && ms >= idle_from && !(bot_from && ms >= bot_from)) goto autop_done;
        if (bot_from && ms >= bot_from) goto autop_bot;
        if (autop == 3 && ms >= 100000) {   /* test: rapid pause/unpause (START taps 0.4 s apart, 4 taps every 6 s) */
            DWORD c = ms % 6000; if (c < 1600 && (c % 400) < 100) g.wButtons |= 0x10;
        } else if (autop == 1 || autop == 3 || ms < 150000) { if (t % 40 == 0) g.wButtons |= 0x10; if (t % 40 == 20) g.bAnalogButtons[0] = 255; }
        else autop_bot: {   /* test bot: wander in circles, attack, pick up / throw, never pause */
            double a = ms / 1700.0;
            g.sThumbLX = (SHORT)(cos(a) * 30000); g.sThumbLY = (SHORT)(sin(a * 0.7) * 30000);
            if (t % 6 < 2) g.bAnalogButtons[0] = 255;          /* A */
            if (t % 9 == 4) g.bAnalogButtons[2] = 255;         /* X */
            if (t % 23 == 11) g.bAnalogButtons[1] = 255;       /* B */
            if ((t / 50) % 4 == 3) g.sThumbRX = 20000;         /* camera */
        }
        autop_done:;
    }
    /* [debug] script (in the demos program: demos_script), for unattended tests: buttons with the second they are
     * tapped at, "A4 D8 D9.5 B20". A B X Y, S = START, K = BACK, U D L R = d-pad */
    if (port == 0) {
        static struct { char b; DWORD ms; } sc[64]; static int nsc = -1; static DWORD t0;
        static const char face[] = "ABXY", digital[] = "UDLRSK";
        if (nsc < 0) {
            wchar_t w[512], ini[MAX_PATH]; char c[512]; nsc = 0; t0 = GetTickCount();
#ifdef DEMOS_RUNTIME
            const wchar_t *k = L"demos_script";
#else
            const wchar_t *k = L"script";
#endif
            swprintf(ini, MAX_PATH, L"%s\\" GAME_INI, g_exe_dir);
            GetPrivateProfileStringW(L"debug", k, L"", w, 512, ini); wcstombs(c, w, sizeof(c));
            for (char *p = strtok(c, " "); p && nsc < 64; p = strtok(NULL, " ")) { sc[nsc].b = p[0]; sc[nsc++].ms = (DWORD)(atof(p + 1) * 1000); }
        }
        DWORD ms = GetTickCount() - t0;
        for (int i = 0; i < nsc; i++) if (ms >= sc[i].ms && ms < sc[i].ms + 150) {
            const char *f = strchr(face, sc[i].b), *d = strchr(digital, sc[i].b);
            { static int last = -1; if (last != i) { last = i; LOG("script: %c at %lu ms", sc[i].b, (unsigned long)ms); } }
            if (f) g.bAnalogButtons[f - face] = 255;
            if (d) g.wButtons |= 1 << (d - digital);
        }
    }
    if (memcmp(&g, &st->Gamepad, sizeof(g))) g_packet[port]++;
    st->dwPacketNumber = g_packet[port];
    st->Gamepad = g;
    return ERROR_SUCCESS;
}
static DWORD WINAPI x_XInputSetState(HANDLE h, uint8_t *fb) {
    DWORD port = (DWORD)(uintptr_t)h - 0x100;
    if (port > 3) return ERROR_DEVICE_NOT_CONNECTED;
    pad_rumble((int)port, *(WORD *)(fb + 66), *(WORD *)(fb + 68));
    *(DWORD *)fb = ERROR_SUCCESS;
    HANDLE ev = *(HANDLE *)(fb + 4); if (ev) SetEvent(ev);
    return ERROR_SUCCESS;
}

static const HookImpl g_xapi[] = {
    { "QueryPerformanceCounter", (void *)x_QueryPerformanceCounter },
    { "QueryPerformanceFrequency", (void *)x_QueryPerformanceFrequency },
    { "XMountUtilityDrive", (void *)x_XMountUtilityDrive },
    { "XFormatUtilityDrive", (void *)x_XFormatUtilityDrive },
    { "XapiVerifyMediaInDrive", (void *)x_XapiVerifyMediaInDrive },
    { "OutputDebugStringA", (void *)x_OutputDebugStringA },
    { "XInitDevices", (void *)x_XInitDevices },
    { "XGetDevices", (void *)x_XGetDevices },
    { "XGetDeviceChanges", (void *)x_XGetDeviceChanges },
    { "XInputOpen", (void *)x_XInputOpen },
    { "XInputClose", (void *)x_XInputClose },
    { "XInputGetState", (void *)x_XInputGetState },
    { "XInputSetState", (void *)x_XInputSetState },
};
const HookImpl *xapi_hooks(int *n) { *n = sizeof(g_xapi) / sizeof(g_xapi[0]); return g_xapi; }
