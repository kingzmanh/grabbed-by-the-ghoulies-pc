/* XAPI replacements: timing, utility drive, controller input (XInput on PC + keyboard). */
#include "common.h"
#include <xinput.h>
#include <math.h>

extern HWND g_hwnd;

/* Xbox QueryPerformanceCounter is the CPU TSC at 733.33 MHz and titles may assume that rate,
 * so the PC counter is rescaled to it. */
#define XBOX_TSC_HZ 733333333LL
static BOOL WINAPI x_QueryPerformanceCounter(LARGE_INTEGER *c) {
    static LARGE_INTEGER f, t0; LARGE_INTEGER t;
    if (!f.QuadPart) { QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0); }
    QueryPerformanceCounter(&t);
    LONGLONG d = t.QuadPart - t0.QuadPart;
    c->QuadPart = (d / f.QuadPart) * XBOX_TSC_HZ + (d % f.QuadPart) * XBOX_TSC_HZ / f.QuadPart;
    return TRUE;
}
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
    if (pad_get((int)port, &ps)) {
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
        if (autop == 3 && ms >= 100000) {   /* test: rapid pause/unpause (START taps 0.4 s apart, 4 taps every 6 s) */
            DWORD c = ms % 6000; if (c < 1600 && (c % 400) < 100) g.wButtons |= 0x10;
        } else if (autop == 1 || autop == 3 || ms < 150000) { if (t % 40 == 0) g.wButtons |= 0x10; if (t % 40 == 20) g.bAnalogButtons[0] = 255; }
        else {   /* test bot: wander in circles, attack, pick up / throw, never pause */
            double a = ms / 1700.0;
            g.sThumbLX = (SHORT)(cos(a) * 30000); g.sThumbLY = (SHORT)(sin(a * 0.7) * 30000);
            if (t % 6 < 2) g.bAnalogButtons[0] = 255;          /* A */
            if (t % 9 == 4) g.bAnalogButtons[2] = 255;         /* X */
            if (t % 23 == 11) g.bAnalogButtons[1] = 255;       /* B */
            if ((t / 50) % 4 == 3) g.sThumbRX = 20000;         /* camera */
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
    { "XInitDevices", (void *)x_XInitDevices },
    { "XGetDevices", (void *)x_XGetDevices },
    { "XGetDeviceChanges", (void *)x_XGetDeviceChanges },
    { "XInputOpen", (void *)x_XInputOpen },
    { "XInputClose", (void *)x_XInputClose },
    { "XInputGetState", (void *)x_XInputGetState },
    { "XInputSetState", (void *)x_XInputSetState },
};
const HookImpl *xapi_hooks(int *n) { *n = sizeof(g_xapi) / sizeof(g_xapi[0]); return g_xapi; }
