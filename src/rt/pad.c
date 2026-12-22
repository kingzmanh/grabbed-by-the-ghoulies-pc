/* Controllers: Xbox/XInput pads plus PlayStation pads (DualShock 4, DualSense, DualSense Edge)
 * read directly over HID (USB and Bluetooth). Every device is presented to the title as an Xbox
 * gamepad on ports 0..3: XInput pads first, then PlayStation pads, in connection order.
 *
 * PlayStation -> Xbox mapping: Cross=A, Circle=B, Square=X, Triangle=Y, L1=White, R1=Black,
 * L2/R2 = analog triggers, Options=Start, Share/Create/touchpad click=Back, L3/R3 = thumbs. */
#include "common.h"
#include <xinput.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>

typedef struct { WORD buttons; BYTE analog[8]; SHORT lx, ly, rx, ry; } PadState;   /* Xbox XINPUT_GAMEPAD layout */

/* ---------------- PlayStation HID devices ---------------- */
enum { PS_DS4 = 1, PS_DS5 = 2 };
typedef struct PsPad {
    int used, type, bt, alive;
    wchar_t path[512];
    HANDLE h, thread;
    USHORT in_len, out_len;
    CRITICAL_SECTION cs;
    PadState st;
    WORD rumble_l, rumble_r, sent_l, sent_r; int rumble_dirty;
    DWORD order;                       /* connection order for port assignment */
} PsPad;

#define MAX_PS 4
static PsPad g_ps[MAX_PS];
static CRITICAL_SECTION g_pad_cs;
static DWORD g_order_counter;

static SHORT stick(BYTE v, int invert) {
    int x = ((int)v - 128) * 258;
    if (x > 32767) x = 32767; if (x < -32768) x = -32768;
    return (SHORT)(invert ? (x == -32768 ? 32767 : -x) : x);
}
static WORD hat_bits(int hat) {
    static const WORD m[8] = { 1, 1 | 8, 8, 2 | 8, 2, 2 | 4, 4, 1 | 4 };   /* up, up-right, right, ... (Xbox: up1 down2 left4 right8) */
    return hat < 8 ? m[hat] : 0;
}

/* face byte: low nibble hat, bit4 Square, 5 Cross, 6 Circle, 7 Triangle
 * shoulder byte: 0 L1, 1 R1, 2 L2, 3 R2, 4 Share/Create, 5 Options, 6 L3, 7 R3
 * extra byte: 0 PS, 1 touchpad click */
static void fill_state(PadState *s, const BYTE *sticks, BYTE face, BYTE sh, BYTE extra, BYTE l2, BYTE r2) {
    memset(s, 0, sizeof(*s));
    s->lx = stick(sticks[0], 0); s->ly = stick(sticks[1], 1); s->rx = stick(sticks[2], 0); s->ry = stick(sticks[3], 1);
    s->buttons = hat_bits(face & 15);
    if (sh & 0x20) s->buttons |= 0x10;                    /* Options -> Start */
    if ((sh & 0x10) || (extra & 2)) s->buttons |= 0x20;   /* Share/Create/touchpad -> Back */
    if (sh & 0x40) s->buttons |= 0x40;                    /* L3 */
    if (sh & 0x80) s->buttons |= 0x80;                    /* R3 */
    s->analog[0] = (face & 0x20) ? 255 : 0;               /* Cross -> A */
    s->analog[1] = (face & 0x40) ? 255 : 0;               /* Circle -> B */
    s->analog[2] = (face & 0x10) ? 255 : 0;               /* Square -> X */
    s->analog[3] = (face & 0x80) ? 255 : 0;               /* Triangle -> Y */
    s->analog[4] = (sh & 0x02) ? 255 : 0;                 /* R1 -> Black */
    s->analog[5] = (sh & 0x01) ? 255 : 0;                 /* L1 -> White */
    s->analog[6] = l2; s->analog[7] = r2;
}

static void parse_report(PsPad *p, const BYTE *r, DWORD n) {
    PadState s;
    if (n < 10) return;
    if (p->type == PS_DS4) {
        int o;
        if (r[0] == 0x01) o = 1;                          /* USB, or Bluetooth before full mode */
        else if (r[0] == 0x11 && n >= 13) o = 3;          /* Bluetooth full report */
        else return;
        fill_state(&s, r + o, r[o + 4], r[o + 5], r[o + 6], r[o + 7], r[o + 8]);
    } else {
        if (r[0] == 0x01 && !p->bt && n >= 11) fill_state(&s, r + 1, r[8], r[9], r[10], r[5], r[6]);          /* USB */
        else if (r[0] == 0x31 && n >= 12) fill_state(&s, r + 2, r[9], r[10], r[11], r[6], r[7]);               /* Bluetooth full */
        else if (r[0] == 0x01) fill_state(&s, r + 1, r[5], r[6], r[7], r[8], r[9]);                            /* Bluetooth simple */
        else return;
    }
    EnterCriticalSection(&p->cs); p->st = s; LeaveCriticalSection(&p->cs);
}

/* CRC32 used by Bluetooth output reports */
static uint32_t crc32_buf(uint32_t crc, const BYTE *d, size_t n) {
    crc = ~crc;
    for (size_t i = 0; i < n; i++) { crc ^= d[i]; for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1))); }
    return ~crc;
}

/* rumble + lightbar (GAME_LIGHTBAR_*) */
static void send_output(PsPad *p, BYTE big, BYTE small_) {
    BYTE buf[80]; memset(buf, 0, sizeof(buf));
    DWORD len = 0;
    if (p->type == PS_DS4) {
        if (!p->bt) { buf[0] = 0x05; buf[1] = 0x07; buf[4] = small_; buf[5] = big; buf[6] = GAME_LIGHTBAR_R; buf[7] = GAME_LIGHTBAR_G; buf[8] = GAME_LIGHTBAR_B; len = 32; }
        else {
            buf[0] = 0x11; buf[1] = 0xC0; buf[3] = 0x07; buf[6] = small_; buf[7] = big; buf[8] = GAME_LIGHTBAR_R; buf[9] = GAME_LIGHTBAR_G; buf[10] = GAME_LIGHTBAR_B;
            BYTE tmp[80]; tmp[0] = 0xA2; memcpy(tmp + 1, buf, 74);
            uint32_t c = crc32_buf(0, tmp, 75); memcpy(buf + 74, &c, 4); len = 78;
        }
    } else {
        BYTE *d; int base;
        if (!p->bt) { buf[0] = 0x02; base = 1; len = 48; }
        else { buf[0] = 0x31; buf[1] = 0x02; base = 2; len = 78; }
        d = buf + base;
        d[0] = 0x03;               /* enable compatible vibration + haptics select */
        d[1] = 0x04;               /* lightbar control enable */
        d[2] = small_; d[3] = big; /* right (weak), left (strong) motors */
        d[41] = 0x02;              /* lightbar setup */
        d[44] = 0x30; d[45] = 0xC0; d[46] = 0x20;   /* RGB */
        if (p->bt) { BYTE tmp[80]; tmp[0] = 0xA2; memcpy(tmp + 1, buf, 74); uint32_t c = crc32_buf(0, tmp, 75); memcpy(buf + 74, &c, 4); }
    }
    if (p->out_len && len > p->out_len) len = p->out_len;
    OVERLAPPED ov = { 0 }; ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    DWORD wr = 0;
    if (!WriteFile(p->h, buf, len, &wr, &ov) && GetLastError() == ERROR_IO_PENDING) {
        /* Windows writes the result into ov and buf: never leave before the request is really over */
        if (WaitForSingleObject(ov.hEvent, 100) != WAIT_OBJECT_0) { CancelIo(p->h); GetOverlappedResult(p->h, &ov, &wr, TRUE); }
    }
    CloseHandle(ov.hEvent);
}

static DWORD WINAPI ps_reader(void *arg) {
    PsPad *p = (PsPad *)arg;
    BYTE *buf = (BYTE *)malloc(p->in_len + 16);
    OVERLAPPED ov = { 0 }; ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    send_output(p, 0, 0);
    while (p->alive) {
        DWORD got = 0; ResetEvent(ov.hEvent);
        BOOL ok = ReadFile(p->h, buf, p->in_len, &got, &ov);
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            DWORD w = WaitForSingleObject(ov.hEvent, 50);
            if (w == WAIT_TIMEOUT) { CancelIo(p->h); GetOverlappedResult(p->h, &ov, &got, TRUE); got = 0; ok = TRUE; }
            else ok = GetOverlappedResult(p->h, &ov, &got, FALSE);
        }
        if (!ok) break;                                   /* unplugged */
        if (got) {
            parse_report(p, buf, got);
            static int logged[MAX_PS]; int idx = (int)(p - g_ps);
            if (logged[idx] < 2 && got > 10) { logged[idx]++;
                LOG("pad: report id %02X len %lu -> LX %d LY %d RX %d RY %d buttons %04X", buf[0], got, p->st.lx, p->st.ly, p->st.rx, p->st.ry, p->st.buttons); }
            static PadState last[MAX_PS];
            if (memcmp(&last[idx], &p->st, sizeof(PadState)) && (p->st.buttons != last[idx].buttons || memcmp(p->st.analog, last[idx].analog, 6)) && ini_int(L"debug", L"verbose", 0))
                LOG("pad %d: buttons %04X A%d B%d X%d Y%d", idx, p->st.buttons, p->st.analog[0], p->st.analog[1], p->st.analog[2], p->st.analog[3]);
            last[idx] = p->st;
        }
        if (p->rumble_dirty) {
            p->rumble_dirty = 0;
            if (p->rumble_l != p->sent_l || p->rumble_r != p->sent_r) {
                p->sent_l = p->rumble_l; p->sent_r = p->rumble_r;
                send_output(p, (BYTE)(p->rumble_l >> 8), (BYTE)(p->rumble_r >> 8));
            }
        }
    }
    LOG("pad: PlayStation controller disconnected");
    CloseHandle(ov.hEvent); free(buf);
    EnterCriticalSection(&g_pad_cs);
    CloseHandle(p->h); p->h = NULL; p->alive = 0; p->used = 0;
    LeaveCriticalSection(&g_pad_cs);
    return 0;
}

static int ps_type(USHORT vid, USHORT pid) {
    if (vid != 0x054C) return 0;
    switch (pid) {
    case 0x05C4: case 0x09CC: case 0x0BA0: return PS_DS4;      /* DualShock 4 v1 / v2 / wireless adapter */
    case 0x0CE6: case 0x0DF2: return PS_DS5;                   /* DualSense / DualSense Edge */
    }
    return 0;
}

static void ps_scan(void) {
    GUID hid; HidD_GetHidGuid(&hid);
    HDEVINFO set = SetupDiGetClassDevsW(&hid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return;
    SP_DEVICE_INTERFACE_DATA ifd = { sizeof(ifd) };
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, NULL, &hid, i, &ifd); i++) {
        BYTE detail_buf[1100]; SP_DEVICE_INTERFACE_DETAIL_DATA_W *det = (SP_DEVICE_INTERFACE_DETAIL_DATA_W *)detail_buf;
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, det, sizeof(detail_buf), NULL, NULL)) continue;
        int known = 0;
        EnterCriticalSection(&g_pad_cs);
        for (int k = 0; k < MAX_PS; k++) if (g_ps[k].used && !_wcsicmp(g_ps[k].path, det->DevicePath)) known = 1;
        LeaveCriticalSection(&g_pad_cs);
        if (known) continue;
        HANDLE h = CreateFileW(det->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;
        HIDD_ATTRIBUTES at = { sizeof(at) };
        int type = HidD_GetAttributes(h, &at) ? ps_type(at.VendorID, at.ProductID) : 0;
        PHIDP_PREPARSED_DATA pre; HIDP_CAPS caps = { 0 };
        if (type && HidD_GetPreparsedData(h, &pre)) { HidP_GetCaps(pre, &caps); HidD_FreePreparsedData(pre); }
        if (!type || caps.InputReportByteLength < 10) { CloseHandle(h); continue; }
        EnterCriticalSection(&g_pad_cs);
        int slot = -1; for (int k = 0; k < MAX_PS; k++) if (!g_ps[k].used) { slot = k; break; }
        if (slot < 0) { LeaveCriticalSection(&g_pad_cs); CloseHandle(h); break; }
        PsPad *p = &g_ps[slot];
        p->used = 1; p->alive = 1; p->type = type; p->h = h;
        p->in_len = caps.InputReportByteLength; p->out_len = caps.OutputReportByteLength;
        p->bt = caps.InputReportByteLength != 64;
        p->order = ++g_order_counter;
        p->rumble_l = p->rumble_r = p->sent_l = p->sent_r = 0; p->rumble_dirty = 0;
        memset(&p->st, 0, sizeof(p->st));
        wcsncpy(p->path, det->DevicePath, 511);
        LeaveCriticalSection(&g_pad_cs);
        if (p->bt) {   /* reading the calibration feature report switches Bluetooth pads to full reports */
            BYTE f[80] = { 0 }; f[0] = type == PS_DS4 ? 0x02 : 0x05;
            HidD_GetFeature(h, f, type == PS_DS4 ? 37 : 41);
        }
        LOG("pad: %s connected over %s (VID %04X PID %04X)", type == PS_DS4 ? "DualShock 4" : "DualSense", p->bt ? "Bluetooth" : "USB", at.VendorID, at.ProductID);
        p->thread = CreateThread(NULL, 0, ps_reader, p, 0, NULL);
        CloseHandle(p->thread);
    }
    SetupDiDestroyDeviceInfoList(set);
}

/* ---------------- XInput (cached: probing an empty slot is slow) ---------------- */
static volatile LONG g_xi_connected[4];

static DWORD WINAPI pad_scan_thread(void *arg) {
    for (;;) {
        for (int i = 0; i < 4; i++) { XINPUT_STATE s; g_xi_connected[i] = XInputGetState(i, &s) == ERROR_SUCCESS; }
        ps_scan();
        Sleep(1500);
    }
}

void pad_init(void) {
    static int done; if (done) return; done = 1;
    InitializeCriticalSection(&g_pad_cs);
    for (int i = 0; i < MAX_PS; i++) InitializeCriticalSection(&g_ps[i].cs);
    for (int i = 0; i < 4; i++) { XINPUT_STATE s; g_xi_connected[i] = XInputGetState(i, &s) == ERROR_SUCCESS; }
    ps_scan();
    CloseHandle(CreateThread(NULL, 0, pad_scan_thread, NULL, 0, NULL));
}

/* ---------------- port assignment ---------------- */
typedef struct { int kind; int index; } PortDev;   /* kind 1 = XInput slot, 2 = PlayStation pad */
static void assign_ports(PortDev out[4]) {
    memset(out, 0, sizeof(PortDev) * 4);
    int n = 0;
    for (int i = 0; i < 4 && n < 4; i++) if (g_xi_connected[i]) { out[n].kind = 1; out[n].index = i; n++; }
    EnterCriticalSection(&g_pad_cs);
    int used[MAX_PS] = { 0 };
    while (n < 4) {
        int best = -1;
        for (int k = 0; k < MAX_PS; k++) if (g_ps[k].used && g_ps[k].alive && !used[k] && (best < 0 || g_ps[k].order < g_ps[best].order)) best = k;
        if (best < 0) break;
        used[best] = 1; out[n].kind = 2; out[n].index = best; n++;
    }
    LeaveCriticalSection(&g_pad_cs);
}

DWORD pad_connected_mask(void) {
    PortDev d[4]; assign_ports(d);
    DWORD m = 0; for (int i = 0; i < 4; i++) if (d[i].kind) m |= 1u << i;
    return m;
}

/* returns 1 if a physical controller sits on this port */
int pad_get(int port, PadState *out) {
    memset(out, 0, sizeof(*out));
    PortDev d[4]; assign_ports(d);
    if (port < 0 || port > 3 || !d[port].kind) return 0;
    if (d[port].kind == 1) {
        XINPUT_STATE s;
        if (XInputGetState(d[port].index, &s) != ERROR_SUCCESS) { g_xi_connected[d[port].index] = 0; return 0; }
        WORD b = s.Gamepad.wButtons;
        if (b & XINPUT_GAMEPAD_DPAD_UP) out->buttons |= 1;
        if (b & XINPUT_GAMEPAD_DPAD_DOWN) out->buttons |= 2;
        if (b & XINPUT_GAMEPAD_DPAD_LEFT) out->buttons |= 4;
        if (b & XINPUT_GAMEPAD_DPAD_RIGHT) out->buttons |= 8;
        if (b & XINPUT_GAMEPAD_START) out->buttons |= 0x10;
        if (b & XINPUT_GAMEPAD_BACK) out->buttons |= 0x20;
        if (b & XINPUT_GAMEPAD_LEFT_THUMB) out->buttons |= 0x40;
        if (b & XINPUT_GAMEPAD_RIGHT_THUMB) out->buttons |= 0x80;
        out->analog[0] = (b & XINPUT_GAMEPAD_A) ? 255 : 0;
        out->analog[1] = (b & XINPUT_GAMEPAD_B) ? 255 : 0;
        out->analog[2] = (b & XINPUT_GAMEPAD_X) ? 255 : 0;
        out->analog[3] = (b & XINPUT_GAMEPAD_Y) ? 255 : 0;
        out->analog[4] = (b & XINPUT_GAMEPAD_RIGHT_SHOULDER) ? 255 : 0;   /* Black */
        out->analog[5] = (b & XINPUT_GAMEPAD_LEFT_SHOULDER) ? 255 : 0;    /* White */
        out->analog[6] = s.Gamepad.bLeftTrigger; out->analog[7] = s.Gamepad.bRightTrigger;
        out->lx = s.Gamepad.sThumbLX; out->ly = s.Gamepad.sThumbLY; out->rx = s.Gamepad.sThumbRX; out->ry = s.Gamepad.sThumbRY;
        return 1;
    }
    PsPad *p = &g_ps[d[port].index];
    EnterCriticalSection(&p->cs); *out = p->st; LeaveCriticalSection(&p->cs);
    return 1;
}

void pad_rumble(int port, WORD left, WORD right) {
    PortDev d[4]; assign_ports(d);
    if (port < 0 || port > 3 || !d[port].kind) return;
    if (d[port].kind == 1) { XINPUT_VIBRATION v = { left, right }; XInputSetState(d[port].index, &v); return; }
    PsPad *p = &g_ps[d[port].index];
    p->rumble_l = left; p->rumble_r = right; p->rumble_dirty = 1;
}
