/* Game window with an options menu bar, owned and pumped by the process main thread. */
#include "common.h"

HWND g_hwnd;
int g_win_w = 1280, g_win_h = 960;
GfxCfg g_cfg = { 2, 0, 2, 0, 0, 16, 100, 0 };
static HMENU g_menu;
static int g_fullscreen;
static WINDOWPLACEMENT g_wp = { sizeof(WINDOWPLACEMENT) };

enum {
    ID_SCALE_BASE = 1000,                 /* +1..+6 */
    ID_ASPECT_43 = 1100, ID_ASPECT_STRETCH, ID_ASPECT_INTEGER, ID_WIDESCREEN = 1110, ID_STRETCH43,
    ID_FILTER_NEAREST = 1200, ID_FILTER_BILINEAR, ID_FILTER_BICUBIC,
    ID_FXAA = 1300, ID_SHARP_OFF = 1310, ID_SHARP_LOW, ID_SHARP_MED, ID_SHARP_HIGH,
    ID_ANISO_OFF = 1400, ID_ANISO_4, ID_ANISO_8, ID_ANISO_16,
    ID_FPS_30 = 1450, ID_FPS_60,
    ID_WIN_1X = 1500, ID_WIN_2X, ID_WIN_3X, ID_FULLSCREEN, ID_SHOWFPS, ID_SCREENSHOT,
    ID_VOL_BASE = 1600,                   /* +0,25,50,75,100 */
    ID_REVERB = 1650,
    ID_SFX_BASE = 1660,                   /* +0,3,6,9,12 dB */
    ID_CONTROLS = 1700, ID_ABOUT,
};
static const int g_scales[] = { 1, 2, 3, 4, 5, 6 };

static void cfg_load(void) {
    g_cfg.scale = ini_int(L"video", L"render_scale", 2);
    if (g_cfg.scale < 1) g_cfg.scale = 1; if (g_cfg.scale > 6) g_cfg.scale = 6;
    g_cfg.aspect = ini_int(L"video", L"aspect", 0) % 3;
    g_cfg.filter = ini_int(L"video", L"filter", 2) % 3;
    g_cfg.fxaa = ini_int(L"video", L"fxaa", 0) ? 1 : 0;
    g_cfg.sharpen = ini_int(L"video", L"sharpen", 0); if (g_cfg.sharpen > 3) g_cfg.sharpen = 3;
    g_cfg.aniso = ini_int(L"video", L"anisotropy", 16);
    if (g_cfg.aniso != 4 && g_cfg.aniso != 8 && g_cfg.aniso != 16) g_cfg.aniso = 1;
    g_cfg.volume = ini_int(L"audio", L"volume", 100); if (g_cfg.volume > 100) g_cfg.volume = 100;
    g_cfg.reverb = ini_int(L"audio", L"reverb", 1) != 0;
    g_cfg.sfx_boost = ini_int(L"audio", L"sfx_boost_db", 6); if (g_cfg.sfx_boost < 0 || g_cfg.sfx_boost > 12) g_cfg.sfx_boost = 6;
    g_cfg.show_fps = ini_int(L"video", L"show_fps", 0) ? 1 : 0;
    g_cfg.fps60 = ini_int(L"video", L"frame_rate", 30) >= 60 ? 1 : 0;
    g_cfg.widescreen = ini_int(L"video", L"widescreen", 1) ? 1 : 0;
    g_cfg.stretch43 = ini_int(L"video", L"stretch_menus", 1) ? 1 : 0;
}
static void ini_set(const wchar_t *sec, const wchar_t *key, int v) {
    wchar_t ini[MAX_PATH], val[16]; swprintf(ini, MAX_PATH, L"%s\\" GAME_INI, g_exe_dir); swprintf(val, 16, L"%d", v);
    WritePrivateProfileStringW(sec, key, val, ini);
}
static void cfg_save(void) {
    ini_set(L"video", L"render_scale", g_cfg.scale); ini_set(L"video", L"aspect", g_cfg.aspect); ini_set(L"video", L"filter", g_cfg.filter);
    ini_set(L"video", L"fxaa", g_cfg.fxaa); ini_set(L"video", L"sharpen", g_cfg.sharpen); ini_set(L"video", L"anisotropy", g_cfg.aniso);
    ini_set(L"video", L"frame_rate", g_cfg.fps60 ? 60 : 30);
    ini_set(L"video", L"show_fps", g_cfg.show_fps); ini_set(L"video", L"widescreen", g_cfg.widescreen); ini_set(L"video", L"stretch_menus", g_cfg.stretch43); ini_set(L"audio", L"volume", g_cfg.volume); ini_set(L"audio", L"reverb", g_cfg.reverb); ini_set(L"audio", L"sfx_boost_db", g_cfg.sfx_boost);
}

static void update_checks(void) {
    if (!g_menu) return;
    CheckMenuRadioItem(g_menu, ID_SCALE_BASE + 1, ID_SCALE_BASE + 6, ID_SCALE_BASE + g_cfg.scale, MF_BYCOMMAND);
    CheckMenuRadioItem(g_menu, ID_ASPECT_43, ID_ASPECT_INTEGER, ID_ASPECT_43 + g_cfg.aspect, MF_BYCOMMAND);
    CheckMenuRadioItem(g_menu, ID_FILTER_NEAREST, ID_FILTER_BICUBIC, ID_FILTER_NEAREST + g_cfg.filter, MF_BYCOMMAND);
    CheckMenuItem(g_menu, ID_WIDESCREEN, MF_BYCOMMAND | (g_cfg.widescreen ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(g_menu, ID_STRETCH43, MF_BYCOMMAND | (g_cfg.stretch43 ? MF_CHECKED : MF_UNCHECKED) | (g_cfg.widescreen ? MF_ENABLED : MF_GRAYED));
    CheckMenuItem(g_menu, ID_FXAA, MF_BYCOMMAND | (g_cfg.fxaa ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuRadioItem(g_menu, ID_SHARP_OFF, ID_SHARP_HIGH, ID_SHARP_OFF + g_cfg.sharpen, MF_BYCOMMAND);
    int a = g_cfg.aniso == 16 ? 3 : g_cfg.aniso == 8 ? 2 : g_cfg.aniso == 4 ? 1 : 0;
    CheckMenuRadioItem(g_menu, ID_ANISO_OFF, ID_ANISO_16, ID_ANISO_OFF + a, MF_BYCOMMAND);
    CheckMenuRadioItem(g_menu, ID_FPS_30, ID_FPS_60, ID_FPS_30 + g_cfg.fps60, MF_BYCOMMAND);
    CheckMenuItem(g_menu, ID_FULLSCREEN, MF_BYCOMMAND | (g_fullscreen ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(g_menu, ID_SHOWFPS, MF_BYCOMMAND | (g_cfg.show_fps ? MF_CHECKED : MF_UNCHECKED));
}

static HMENU build_menu(void) {
    HMENU bar = CreateMenu(), video = CreatePopupMenu(), res = CreatePopupMenu(), asp = CreatePopupMenu(), filt = CreatePopupMenu(),
          sharp = CreatePopupMenu(), aniso = CreatePopupMenu(), rate = CreatePopupMenu(), view = CreatePopupMenu(), win = CreatePopupMenu(), help = CreatePopupMenu();
    for (int i = 0; i < 6; i++) {
        wchar_t t[96]; int s = g_scales[i];
        swprintf(t, 96, L"%dx  (%dx%d)%s", s, 640 * s, 480 * s, s == 1 ? L"  Native" : s == 2 ? L"  720p-class" : s == 3 ? L"  1080p-class" : s == 4 ? L"  1440p-class" : s == 6 ? L"  4K-class" : L"");
        AppendMenuW(res, MF_STRING, ID_SCALE_BASE + s, t);
    }
    AppendMenuW(asp, MF_STRING, ID_WIDESCREEN, L"Widescreen 16:9  (the game's own wide view)");
    AppendMenuW(asp, MF_STRING, ID_STRETCH43, L"Fill the screen on 4:3 menus and hint screens");
    AppendMenuW(asp, MF_SEPARATOR, 0, NULL);
    AppendMenuW(asp, MF_STRING, ID_ASPECT_43, L"Keep aspect  (black bars if the window doesn't match)");
    AppendMenuW(asp, MF_STRING, ID_ASPECT_STRETCH, L"Stretch to window");
    AppendMenuW(asp, MF_STRING, ID_ASPECT_INTEGER, L"Integer scaling  (pixel-exact)");
    AppendMenuW(filt, MF_STRING, ID_FILTER_NEAREST, L"Nearest  (sharp pixels)");
    AppendMenuW(filt, MF_STRING, ID_FILTER_BILINEAR, L"Bilinear  (smooth)");
    AppendMenuW(filt, MF_STRING, ID_FILTER_BICUBIC, L"Bicubic  (sharp + smooth)");
    AppendMenuW(sharp, MF_STRING, ID_SHARP_OFF, L"Off");
    AppendMenuW(sharp, MF_STRING, ID_SHARP_LOW, L"Low");
    AppendMenuW(sharp, MF_STRING, ID_SHARP_MED, L"Medium");
    AppendMenuW(sharp, MF_STRING, ID_SHARP_HIGH, L"High");
    AppendMenuW(aniso, MF_STRING, ID_ANISO_OFF, L"Game default");
    AppendMenuW(aniso, MF_STRING, ID_ANISO_4, L"4x");
    AppendMenuW(aniso, MF_STRING, ID_ANISO_8, L"8x");
    AppendMenuW(aniso, MF_STRING, ID_ANISO_16, L"16x");
    AppendMenuW(rate, MF_STRING, ID_FPS_30, L"30 fps  (original)");
    AppendMenuW(rate, MF_STRING, ID_FPS_60, L"60 fps");
    AppendMenuW(video, MF_POPUP, (UINT_PTR)res, L"&Internal Resolution");
    AppendMenuW(video, MF_POPUP, (UINT_PTR)rate, L"Frame &Rate");
    AppendMenuW(video, MF_POPUP, (UINT_PTR)asp, L"&Aspect Ratio");
    AppendMenuW(video, MF_POPUP, (UINT_PTR)filt, L"Upscale &Filter");
    AppendMenuW(video, MF_STRING, ID_FXAA, L"Anti-aliasing (&FXAA)");
    AppendMenuW(video, MF_POPUP, (UINT_PTR)sharp, L"&Sharpening (contrast adaptive)");
    AppendMenuW(video, MF_POPUP, (UINT_PTR)aniso, L"&Texture Filtering (anisotropic)");
    for (int k = 1; k <= 3; k++) { wchar_t t[32]; swprintf(t, 32, L"%d x %d", g_cfg.widescreen ? 640 * k * 4 / 3 : 640 * k, 480 * k); if (g_cfg.widescreen && k > 1) swprintf(t, 32, L"%d x %d", 640 * k, 360 * k); AppendMenuW(win, MF_STRING, ID_WIN_1X + k - 1, t); }
    AppendMenuW(view, MF_POPUP, (UINT_PTR)win, L"&Window Size");
    AppendMenuW(view, MF_STRING, ID_FULLSCREEN, L"&Fullscreen\tAlt+Enter");
    AppendMenuW(view, MF_SEPARATOR, 0, NULL);
    AppendMenuW(view, MF_STRING, ID_SHOWFPS, L"Show FPS in title");
    AppendMenuW(view, MF_STRING, ID_SCREENSHOT, L"Screenshot\tF12");
    AppendMenuW(help, MF_STRING, ID_CONTROLS, L"&Controls...");
    AppendMenuW(help, MF_STRING, ID_ABOUT, L"&About...");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)video, L"&Video");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)view, L"Vie&w");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)help, L"&Help");
    return bar;
}

static void set_client_size(HWND h, int w, int ht) {
    if (g_fullscreen) return;
    ShowWindow(h, SW_RESTORE);
    RECT r = { 0, 0, w, ht }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, TRUE);
    SetWindowPos(h, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
}

static void toggle_fullscreen(HWND h) {
    LONG st = GetWindowLongW(h, GWL_STYLE);
    if (!g_fullscreen) {
        MONITORINFO mi = { sizeof(mi) };
        if (GetWindowPlacement(h, &g_wp) && GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            SetMenu(h, NULL);
            SetWindowLongW(h, GWL_STYLE, st & ~WS_OVERLAPPEDWINDOW);
            SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            g_fullscreen = 1;
        }
    } else {
        SetWindowLongW(h, GWL_STYLE, st | WS_OVERLAPPEDWINDOW);
        SetMenu(h, g_menu);
        SetWindowPlacement(h, &g_wp);
        SetWindowPos(h, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_fullscreen = 0;
    }
    ShowCursor(TRUE);
    update_checks();
}

/* the window goes along when the game starts the demos program and back (launch.c) */
int window_state_get(WindowState *s) {
    s->fullscreen = g_fullscreen;
    if (g_fullscreen) s->place = g_wp;
    else { s->place.length = sizeof(s->place); if (!g_hwnd || !GetWindowPlacement(g_hwnd, &s->place)) return 0; }
    return 1;
}

static void on_command(HWND h, int id) {
    if (id > ID_SCALE_BASE && id <= ID_SCALE_BASE + 6) g_cfg.scale = id - ID_SCALE_BASE;
    else if (id >= ID_ASPECT_43 && id <= ID_ASPECT_INTEGER) g_cfg.aspect = id - ID_ASPECT_43;
    else if (id >= ID_FILTER_NEAREST && id <= ID_FILTER_BICUBIC) g_cfg.filter = id - ID_FILTER_NEAREST;
    else if (id == ID_FXAA) g_cfg.fxaa = !g_cfg.fxaa;
    else if (id >= ID_SHARP_OFF && id <= ID_SHARP_HIGH) g_cfg.sharpen = id - ID_SHARP_OFF;
    else if (id >= ID_ANISO_OFF && id <= ID_ANISO_16) { static const int a[] = { 1, 4, 8, 16 }; g_cfg.aniso = a[id - ID_ANISO_OFF]; }
    else if (id == ID_FPS_30 || id == ID_FPS_60) g_cfg.fps60 = id - ID_FPS_30;
    else if (id >= ID_WIN_1X && id <= ID_WIN_3X) { int k = id - ID_WIN_1X + 1;
        if (!g_cfg.widescreen) set_client_size(h, 640 * k, 480 * k); else if (k == 1) set_client_size(h, 854, 480); else set_client_size(h, 640 * k, 360 * k); }
    else if (id == ID_STRETCH43) g_cfg.stretch43 = !g_cfg.stretch43;
    else if (id == ID_WIDESCREEN) { g_cfg.widescreen = !g_cfg.widescreen; cfg_save(); update_checks();
        MessageBoxW(h, L"Restart the game to switch between widescreen 16:9 and the original 4:3 view.", L"Widescreen", MB_OK | MB_ICONINFORMATION); return; }
    else if (id == ID_FULLSCREEN) toggle_fullscreen(h);
    else if (id == ID_SHOWFPS) { g_cfg.show_fps = !g_cfg.show_fps; if (!g_cfg.show_fps) SetWindowTextW(h, GAME_NAME); }
    else if (id == ID_SCREENSHOT) { extern volatile LONG g_shot_request; g_shot_request = 1; }
    else if (id == ID_CONTROLS)
        MessageBoxW(h, L"Controllers: Xbox (XInput) and PlayStation (DualShock 4 / DualSense, USB or Bluetooth).\n"
                       L"  Cross/Circle/Square/Triangle = A/B/X/Y, L1/R1 = White/Black, L2/R2 = triggers, Options = Start, Share/touchpad = Back\n\n"
                       L"Keyboard (player 1):\n  Move: W A S D    Camera: Numpad 8/4/2/6    D-pad: arrow keys\n"
                       L"  A: Space or J   B: K   X: U   Y: I   Black: O   White: P\n  Triggers: Q / E   Start: Enter   Back: Esc\n\n"
                       L"Alt+Enter: fullscreen    F12: screenshot", L"Controls", MB_OK | MB_ICONINFORMATION);
    else if (id == ID_ABOUT)
        MessageBoxW(h, GAME_NAME L" - PC native port\n\nThe original Xbox game code runs natively; the Xbox system, Direct3D 8, "
                       L"DirectSound and input are replaced with Windows, Direct3D 9, XAudio2 and XInput/HID.", L"About", MB_OK | MB_ICONINFORMATION);
    else return;
    cfg_save();
    update_checks();
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CLOSE: LOG("window closed - exit"); TerminateProcess(GetCurrentProcess(), 0); return 0;
    case WM_COMMAND: on_command(h, LOWORD(w)); return 0;
    case WM_INITMENUPOPUP: update_checks(); break;
    case WM_SYSKEYDOWN:
        if (w == VK_RETURN) { toggle_fullscreen(h); return 0; }
        break;
    case WM_SYSCHAR: if (w == VK_RETURN) return 0; break;
    }
    return DefWindowProcW(h, m, w, l);
}

void window_set_title_fps(float fps) {
    static DWORD last; DWORD now = GetTickCount();
    if (!g_hwnd || now - last < 500) return;
    last = now;
    wchar_t t[128]; swprintf(t, 128, GAME_NAME L"  -  %.0f fps  -  %dx (%dx%d)", fps, (int)g_cfg.scale, (g_cfg.widescreen ? 640 * 4 / 3 : 640) * (int)g_cfg.scale, 480 * (int)g_cfg.scale);
    SendMessageTimeoutW(g_hwnd, WM_SETTEXT, 0, (LPARAM)t, SMTO_ABORTIFHUNG, 50, NULL);
}

void window_init(void) {
    cfg_load();
    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = wndproc; wc.hInstance = GetModuleHandleW(NULL);
    extern HICON g_icon_big, g_icon_small;
    wc.hIcon = g_icon_big; wc.hIconSm = g_icon_small;
    wc.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512)); wc.lpszClassName = GAME_WNDCLASS;
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassExW(&wc);
    g_win_w = ini_int(L"video", L"width", 1280);
    g_win_h = ini_int(L"video", L"height", 960);
    if (g_cfg.widescreen && g_win_w * 3 == g_win_h * 4) g_win_w = g_win_h * 16 / 9;   /* 4:3 window saved before widescreen: widen it */
    g_menu = build_menu();
    RECT r = { 0, 0, g_win_w, g_win_h }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, TRUE);
    g_hwnd = CreateWindowExW(0, GAME_WNDCLASS, GAME_NAME, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             r.right - r.left, r.bottom - r.top, NULL, g_menu, wc.hInstance, NULL);
    update_checks();
    if (ini_int(L"debug", L"hidden", 0)) { g_cfg.volume = 0; return; }   /* unattended test runs: no window, no sound */
    const WindowState *ws = launch_resume_window();
    if (ws) { SetWindowPlacement(g_hwnd, &ws->place); if (ws->fullscreen) toggle_fullscreen(g_hwnd); SetForegroundWindow(g_hwnd); }
    else ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);
}

void window_message_loop(void) {
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
}
