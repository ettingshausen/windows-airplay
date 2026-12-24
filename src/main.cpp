// main.cpp - WinAirplay: AirPlay Receiver for Windows 11
// Entry point, window management, settings UI, and application lifecycle

#include "utils.h"
#include "airplay_server.h"
#include "mdns_advertiser.h"
#include "resource.h"
#include <shellapi.h>
#include <shellscalingapi.h>
#include <iphlpapi.h>
#include <share.h>
#include <dwmapi.h>
#include <windowsx.h>
#include <string>
#include <vector>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <cstdio>
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "msimg32.lib")

// Application state
static AirplayServer* g_server = nullptr;
static MDNSAdvertiser* g_mdns = nullptr;
static HINSTANCE g_hInstance = nullptr;
static HWND g_hWnd = nullptr;
static HICON g_iconLarge = nullptr;
static HICON g_iconSmall = nullptr;
static UINT g_msgTaskbarCreated = 0;
static bool g_lastVideoActive = false;
static bool g_running = true;
static bool g_fullscreen = false;
static std::string g_localIP = "0.0.0.0";
static std::string g_statusText = "Waiting for AirPlay connection";

static const int kDefaultWidth = 1280;
static const int kDefaultHeight = 720;

// Palette: graphite ink, cool slate surfaces, signal-blue accent, amber PIN
static const COLORREF kInk = RGB(10, 13, 19);
static const COLORREF kText = RGB(240, 244, 250);
static const COLORREF kMuted = RGB(137, 153, 174);
static const COLORREF kAccent = RGB(79, 168, 255);
static const COLORREF kPin = RGB(255, 209, 102);

static int g_decodeMode = 0; // 0 = hardware (default, software fallback), 1 = software
static int g_hiDpiMode = 1; // 1 = HiDPI Retina panel (default), 0 = native display geometry
static int g_lastAutoW = 0;
static int g_lastAutoH = 0;

// Windowed/fullscreen state
static DWORD g_windowedStyle = 0;
static DWORD g_windowedExStyle = 0;
static RECT g_savedWindowRect = {};
static bool g_wasZoomed = false;

// Waiting-screen interaction state
static RECT g_mainSettingsRect = {};
static bool g_mainSettingsHover = false;
static bool g_mainTracking = false;

// Settings window state
static HWND g_settingsHwnd = nullptr;
static int g_settingsPendingDecode = 0;
static int g_settingsPendingDisplay = 1;
static int g_settingsHoverDisplay = -1;
static int g_settingsHoverDecode = -1;
static int g_settingsHoverBtn = 0;   // 1 = apply, 2 = cancel
static bool g_settingsTracking = false;
static RECT g_settingsDisplayRects[2] = {};
static RECT g_settingsDecodeRects[2] = {};
static RECT g_settingsApplyRect = {};
static RECT g_settingsCancelRect = {};

// Menu / command IDs
#define WM_TRAYICON (WM_USER + 100)
#define WM_APP_REFRESH_WELCOME (WM_APP + 101)
#define IDT_CURSOR_HIDE 1
static const UINT kCursorHideDelayMs = 5000;
static bool g_cursorHidden = false;
enum : UINT {
    ID_TRAY_SHOW = 2001,
    IDM_EXIT = 2002,
    IDM_SETTINGS = 2003,
    IDM_FULLSCREEN = 2004,
    IDM_MINIMIZE = 2005,
};

// Forward declarations
LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
static void OpenSettingsWindow(HWND parent);
static void ToggleFullscreenWindow();
static void ExitFullscreen();
static void PresentWelcomePage();
static void CreateTrayIcon(HWND hwnd);
static void RemoveTrayIcon(HWND hwnd);

static void LoadAppIcons(HINSTANCE hInst) {
    int cx = GetSystemMetrics(SM_CXICON);
    int cy = GetSystemMetrics(SM_CYICON);
    int sx = GetSystemMetrics(SM_CXSMICON);
    int sy = GetSystemMetrics(SM_CYSMICON);
    g_iconLarge = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                                    cx, cy, LR_DEFAULTCOLOR);
    g_iconSmall = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                                    sx, sy, LR_DEFAULTCOLOR);
    if (!g_iconLarge) g_iconLarge = LoadIconW(nullptr, IDI_APPLICATION);
    if (!g_iconSmall) g_iconSmall = g_iconLarge;
}

// ---------- Small UI helpers ----------
static int GetWindowDpiSafe(HWND hwnd) {
    UINT d = hwnd ? GetDpiForWindow(hwnd) : 0;
    return d ? (int)d : 96;
}

static HFONT CreateUiFont(int pixelHeight, int weight, bool mono = false) {
    return CreateFontW(-std::max(1, pixelHeight), 0, 0, 0, weight, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                       mono ? L"Consolas" : L"Segoe UI");
}

static void DrawRounded(HDC hdc, RECT r, int radius, COLORREF fill, COLORREF border, int borderWidth = 1) {
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = borderWidth > 0 ? CreatePen(PS_SOLID, borderWidth, border) : (HPEN)GetStockObject(NULL_PEN);
    HGDIOBJ ob = SelectObject(hdc, br);
    HGDIOBJ op = SelectObject(hdc, pen);
    RoundRect(hdc, r.left, r.top, r.right, r.bottom, radius * 2, radius * 2);
    SelectObject(hdc, ob);
    SelectObject(hdc, op);
    DeleteObject(br);
    if (borderWidth > 0) DeleteObject(pen);
}

static void DrawTextIn(HDC hdc, const std::wstring& text, RECT r, HFONT font,
                       COLORREF color, UINT flags) {
    HGDIOBJ of = SelectObject(hdc, font);
    SetTextColor(hdc, color);
    SetBkMode(hdc, TRANSPARENT);
    DrawTextW(hdc, text.c_str(), (int)text.size(), &r, flags | DT_NOPREFIX);
    SelectObject(hdc, of);
}

static void DrawHLine(HDC hdc, int x1, int x2, int y, COLORREF color) {
    HPEN pen = CreatePen(PS_SOLID, 1, color);
    HGDIOBJ op = SelectObject(hdc, pen);
    MoveToEx(hdc, x1, y, nullptr);
    LineTo(hdc, x2, y);
    SelectObject(hdc, op);
    DeleteObject(pen);
}

// Distinctive brand mark: blue-to-violet tile with a white cast glyph.
static void DrawBrandMark(HDC hdc, int x, int y, int size) {
    auto pct = [size](int v) { return size * v / 100; };
    int radius = std::max(3, pct(27));
    HRGN rgn = CreateRoundRectRgn(x, y, x + size + 1, y + size + 1, radius, radius);
    int saved = SaveDC(hdc);
    SelectClipRgn(hdc, rgn);
    auto c16 = [](int v) -> COLOR16 { return (COLOR16)(v * 257); };
    TRIVERTEX v[2] = {
        { x, y, c16(79), c16(168), c16(255), 0 },
        { x + size, y + size, c16(122), c16(108), c16(255), 0 },
    };
    GRADIENT_RECT g = { 0, 1 };
    GradientFill(hdc, v, 2, &g, 1, GRADIENT_FILL_RECT_H);
    RestoreDC(hdc, saved);
    DeleteObject(rgn);

    int cx = x + size / 2;
    int apexY = y + pct(49);
    int baseY = y + pct(80);
    int half = std::max(2, pct(20));
    int cy = apexY + pct(2);
    int penW = std::max(1, pct(5));
    LOGBRUSH lb = { BS_SOLID, RGB(255, 255, 255), 0 };
    HPEN pen = ExtCreatePen(PS_GEOMETRIC | PS_SOLID | PS_ENDCAP_ROUND | PS_JOIN_ROUND,
                            penW, &lb, 0, nullptr);
    HGDIOBJ oldPen = SelectObject(hdc, pen);
    const double pi = 3.14159265358979323846;
    int radii[2] = { pct(15), pct(27) };
    for (int r : radii) {
        if (r < 1) continue;
        POINT pts[17];
        for (int i = 0; i < 17; i++) {
            double t = (pi + 0.38) + (pi - 0.76) * i / 16.0;
            pts[i].x = (LONG)std::lround(cx + r * std::cos(t));
            pts[i].y = (LONG)std::lround(cy + r * std::sin(t));
        }
        Polyline(hdc, pts, 17);
    }
    HBRUSH wb = CreateSolidBrush(RGB(255, 255, 255));
    HGDIOBJ ob = SelectObject(hdc, wb);
    HGDIOBJ op = SelectObject(hdc, GetStockObject(NULL_PEN));
    POINT tri[3] = { { cx, apexY }, { cx - half, baseY }, { cx + half, baseY } };
    Polygon(hdc, tri, 3);
    SelectObject(hdc, op);
    SelectObject(hdc, ob);
    DeleteObject(wb);
    SelectObject(hdc, oldPen);
    DeleteObject(pen);
}

struct MonitorMetrics {
    RECT rect = {};
    RECT work = {};
    int modeW = 0;
    int modeH = 0;
    std::wstring label;
};

static bool QueryMonitor(HWND hwnd, MonitorMetrics& mm) {
    HMONITOR mon = MonitorFromWindow(hwnd ? hwnd : GetDesktopWindow(), MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;
    mm.rect = mi.rcMonitor;
    mm.work = mi.rcWork;
    mm.modeW = mi.rcMonitor.right - mi.rcMonitor.left;
    mm.modeH = mi.rcMonitor.bottom - mi.rcMonitor.top;
    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
        dm.dmPelsWidth > 0 && dm.dmPelsHeight > 0) {
        mm.modeW = (int)dm.dmPelsWidth;
        mm.modeH = (int)dm.dmPelsHeight;
    }
    std::wstring name(mi.szDevice);
    size_t slash = name.rfind(L'\\');
    if (slash != std::wstring::npos) name = name.substr(slash + 1);
    if (name.empty()) name = L"display";
    mm.label = name;
    return true;
}

// ---------- Settings persistence ----------
static std::wstring GetSettingsPath() {
    wchar_t appData[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH)) return L"";
    std::wstring dir = std::wstring(appData) + L"\\WinAirplay";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\settings.ini";
}

static void LoadSettings() {
    std::wstring path = GetSettingsPath();
    if (path.empty()) return;
    wchar_t dbuf[32] = {};
    GetPrivateProfileStringW(L"video", L"decode", L"hardware", dbuf, 32, path.c_str());
    g_decodeMode = (wcscmp(dbuf, L"software") == 0) ? 1 : 0;
    wchar_t hbuf[32] = {};
    GetPrivateProfileStringW(L"video", L"HiDPI", L"enabled", hbuf, 32, path.c_str());
    g_hiDpiMode = (wcscmp(hbuf, L"disabled") == 0) ? 0 : 1;
    LOG_INFO("Settings: decode=%ls, HiDPI=%ls", dbuf, hbuf);
}

static void SaveSettings() {
    std::wstring path = GetSettingsPath();
    if (path.empty()) return;
    WritePrivateProfileStringW(L"video", L"decode", g_decodeMode == 1 ? L"software" : L"hardware", path.c_str());
    WritePrivateProfileStringW(L"video", L"HiDPI", g_hiDpiMode == 1 ? L"enabled" : L"disabled", path.c_str());
    LOG_INFO("Settings: saved decode=%s, HiDPI=%s",
             g_decodeMode == 1 ? "software" : "hardware", g_hiDpiMode == 1 ? "enabled" : "disabled");
}


// ---------- Window sizing / display / decode ----------
static void ResizeMainWindowToClient(int videoW, int videoH) {
    if (!g_hWnd || videoW <= 0 || videoH <= 0 || g_fullscreen) return;
    if (IsZoomed(g_hWnd)) ShowWindow(g_hWnd, SW_RESTORE);
    MonitorMetrics mm;
    if (!QueryMonitor(g_hWnd, mm)) return;
    RECT fr = { 0, 0, videoW, videoH };
    AdjustWindowRectEx(&fr, WS_OVERLAPPEDWINDOW, FALSE, 0);
    int overW = (fr.right - fr.left) - videoW;
    int overH = (fr.bottom - fr.top) - videoH;
    int workW = mm.work.right - mm.work.left;
    int workH = mm.work.bottom - mm.work.top;
    const int margin = 24;
    int maxClientW = std::max(320, workW - 2 * margin - overW);
    int maxClientH = std::max(180, workH - 2 * margin - overH);
    double scale = 1.0;
    if (videoW > maxClientW || videoH > maxClientH) {
        double sw = (double)maxClientW / videoW;
        double sh = (double)maxClientH / videoH;
        scale = std::min(sw, sh);
        if (scale < 0.05) scale = 0.05;
    }
    int clientW = std::max(1, (int)(videoW * scale));
    int clientH = std::max(1, (int)(videoH * scale));
    int outerW = clientW + overW;
    int outerH = clientH + overH;
    int x = mm.work.left + (workW - outerW) / 2;
    int y = mm.work.top + (workH - outerH) / 2;
    SetWindowPos(g_hWnd, nullptr, x, y, outerW, outerH, SWP_NOZORDER | SWP_NOACTIVATE);
    LOG_INFO("UI: window fitted to %dx%d (client %dx%d, outer %dx%d)",
             videoW, videoH, clientW, clientH, outerW, outerH);
}

// Return from mirroring to the idle welcome page after the sender stops.
static void ReturnToWelcomeScreen() {
    if (!g_hWnd) return;
    if (g_fullscreen) ExitFullscreen();
    g_lastAutoW = 0;
    g_lastAutoH = 0;
    ResizeMainWindowToClient(kDefaultWidth, kDefaultHeight);
    InvalidateRect(g_hWnd, nullptr, FALSE);
    if (IsWindowVisible(g_hWnd)) UpdateWindow(g_hWnd);
    PresentWelcomePage();
    LOG_INFO("UI: returned to welcome screen");
}

static void ApplyDisplayMode(int mode, bool persist) {
    g_hiDpiMode = (mode == 1) ? 1 : 0;
    if (g_server) {
        if (g_hiDpiMode) {
            // Present a 13-inch 3200x1800 Retina panel. macOS then exposes
            // scaled HiDPI modes (e.g. 1600x900, 1280x720) in its Displays UI.
            g_server->SetDisplayGeometry(3200, 1800, 3200, 1800, 287, 162);
        } else {
            MonitorMetrics mm;
            int w = 1920, h = 1080;
            if (QueryMonitor(g_hWnd, mm)) {
                if (mm.modeW > 0) w = mm.modeW;
                if (mm.modeH > 0) h = mm.modeH;
            }
            g_server->SetDisplayGeometry(w, h, w, h, 0, 0);
        }
    }
    if (persist) SaveSettings();
    if (g_hWnd) InvalidateRect(g_hWnd, nullptr, FALSE);
}

static void ApplyDecodeMode(int mode, bool persist) {
    g_decodeMode = (mode == 1) ? 1 : 0;
    if (g_server && g_server->GetDecoder()) {
        g_server->GetDecoder()->SetDecodeMode(g_decodeMode == 0
            ? H264Decoder::DecodeMode::Hardware
            : H264Decoder::DecodeMode::Software);
    }
    if (persist) SaveSettings();
    if (g_hWnd) InvalidateRect(g_hWnd, nullptr, FALSE);
}

// Fullscreen cursor auto-hide: keep the local pointer out of the way of the
// mirrored Mac cursor once the user has stopped moving it for 5 seconds.
static void CancelCursorHideTimer(HWND hwnd, bool restoreCursor) {
    if (!hwnd) return;
    KillTimer(hwnd, IDT_CURSOR_HIDE);
    if (g_cursorHidden) {
        g_cursorHidden = false;
        if (restoreCursor) SetCursor(LoadCursor(nullptr, IDC_ARROW));
    }
}

static void ResetCursorHideTimer(HWND hwnd) {
    if (!g_fullscreen || !hwnd) return;
    SetTimer(hwnd, IDT_CURSOR_HIDE, kCursorHideDelayMs, nullptr);
}

static void RevealFullscreenCursor(HWND hwnd) {
    if (!g_fullscreen || !hwnd) return;
    if (g_cursorHidden) {
        g_cursorHidden = false;
        SetCursor(LoadCursor(nullptr, IDC_ARROW));
        LOG_INFO("UI: fullscreen cursor revealed");
    }
    SetTimer(hwnd, IDT_CURSOR_HIDE, kCursorHideDelayMs, nullptr);
}

static void EnterFullscreen() {
    if (g_fullscreen || !g_hWnd) return;
    MonitorMetrics mm;
    if (!QueryMonitor(g_hWnd, mm)) return;
    if (IsIconic(g_hWnd)) ShowWindow(g_hWnd, SW_RESTORE);
    g_windowedStyle = (DWORD)GetWindowLongPtrW(g_hWnd, GWL_STYLE) & ~WS_MAXIMIZE;
    g_windowedExStyle = (DWORD)GetWindowLongPtrW(g_hWnd, GWL_EXSTYLE);
    g_savedWindowRect = {};
    GetWindowRect(g_hWnd, &g_savedWindowRect);
    g_wasZoomed = IsZoomed(g_hWnd) != FALSE;
    g_fullscreen = true;

    DWORD newStyle = (g_windowedStyle & ~(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX |
                                           WS_MAXIMIZEBOX | WS_SYSMENU)) | WS_POPUP | WS_VISIBLE;
    DWORD newExStyle = g_windowedExStyle & ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME);
    SetWindowLongPtrW(g_hWnd, GWL_STYLE, newStyle);
    SetWindowLongPtrW(g_hWnd, GWL_EXSTYLE, newExStyle);
    int w = mm.rect.right - mm.rect.left;
    int h = mm.rect.bottom - mm.rect.top;
    SetWindowPos(g_hWnd, HWND_TOP, mm.rect.left, mm.rect.top, w, h,
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    SetForegroundWindow(g_hWnd);
    g_cursorHidden = false;
    ResetCursorHideTimer(g_hWnd);
    LOG_INFO("UI: fullscreen %dx%d, display mode %dx%d", w, h, mm.modeW, mm.modeH);
}

static void ExitFullscreen() {
    if (!g_fullscreen || !g_hWnd) return;
    g_fullscreen = false;
    CancelCursorHideTimer(g_hWnd, true);
    SetWindowLongPtrW(g_hWnd, GWL_STYLE, g_windowedStyle);
    SetWindowLongPtrW(g_hWnd, GWL_EXSTYLE, g_windowedExStyle);

    bool wasZoomed = g_wasZoomed;
    RECT r = g_savedWindowRect;
    if (r.right <= r.left || r.bottom <= r.top) {
        r = { 100, 100, 100 + kDefaultWidth, 100 + kDefaultHeight };
        AdjustWindowRectEx(&r, WS_OVERLAPPEDWINDOW, FALSE, 0);
    }
    SetWindowPos(g_hWnd, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                 SWP_NOZORDER | SWP_FRAMECHANGED);
    if (g_server) {
        g_lastAutoW = g_server->GetDecoder()->GetSourceWidth();
        g_lastAutoH = g_server->GetDecoder()->GetSourceHeight();
    }
    g_wasZoomed = false;
    ShowWindow(g_hWnd, SW_SHOW);
    if (wasZoomed) ShowWindow(g_hWnd, SW_MAXIMIZE);
    SetForegroundWindow(g_hWnd);
    LOG_INFO("UI: fullscreen exited");
}

static void ToggleFullscreenWindow() {
    if (g_fullscreen) ExitFullscreen();
    else EnterFullscreen();
}

static void RestoreMainWindow(HWND hwnd) {
    ShowWindow(hwnd, SW_SHOW);
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    SetForegroundWindow(hwnd);
}

static void RequestExit(HWND hwnd) {
    g_running = false;
    RemoveTrayIcon(hwnd);
    PostQuitMessage(0);
}

// ---------- Popup menu (right-click and tray) ----------
static void ShowAppMenu(HWND hwnd, POINT pt, bool fromTray) {
    HMENU menu = CreatePopupMenu();
    if (fromTray) {
        AppendMenuW(menu, MF_STRING, ID_TRAY_SHOW, L"Show WinAirplay");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(menu, MF_STRING, IDM_SETTINGS, L"Settings...\tCtrl+,");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_fullscreen ? MF_CHECKED : 0), IDM_FULLSCREEN,
                g_fullscreen ? L"Exit fullscreen\tF11" : L"Fullscreen\tF11");
    if (!g_fullscreen) {
        AppendMenuW(menu, MF_STRING, IDM_MINIMIZE, L"Hide to tray");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Exit WinAirplay");
    if (pt.x == 0 && pt.y == 0) GetCursorPos(&pt);
    if (g_fullscreen) CancelCursorHideTimer(hwnd, true);
    SetForegroundWindow(hwnd);
    int cmd = (int)TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                                  pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
    if (g_fullscreen) ResetCursorHideTimer(hwnd);
    if (cmd) SendMessageW(hwnd, WM_COMMAND, (WPARAM)cmd, 0);
    PostMessageW(hwnd, WM_NULL, 0, 0);
}

// ---------- Settings window ----------
static std::wstring FormatPin(const std::string& pin) {
    std::wstring w(pin.begin(), pin.end());
    if (w.size() == 8) w.insert(w.begin() + 4, L' ');
    return w;
}

static int SettingsHitTest(POINT pt, int* outDisplay, int* outDecode) {
    if (outDisplay) {
        *outDisplay = -1;
        for (int i = 0; i < 2; i++) {
            if (PtInRect(&g_settingsDisplayRects[i], pt)) { *outDisplay = i; break; }
        }
    }
    if (outDecode) {
        *outDecode = -1;
        for (int i = 0; i < 2; i++) {
            if (PtInRect(&g_settingsDecodeRects[i], pt)) { *outDecode = i; break; }
        }
    }
    if (PtInRect(&g_settingsApplyRect, pt)) return 1;
    if (PtInRect(&g_settingsCancelRect, pt)) return 2;
    return 0;
}

static void PaintSettingsWindow(HWND hwnd, HDC hdc) {
    RECT cr;
    GetClientRect(hwnd, &cr);
    int cw = cr.right - cr.left;
    int ch = cr.bottom - cr.top;
    if (cw <= 0 || ch <= 0) return;
    int dpi = GetWindowDpiSafe(hwnd);
    auto P = [dpi](int v) { return MulDiv(v, dpi, 96); };

    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
    HGDIOBJ oldBmp = SelectObject(mem, bmp);

    HBRUSH bg = CreateSolidBrush(RGB(9, 12, 18));
    FillRect(mem, &cr, bg);
    DeleteObject(bg);

    const int mx = P(32);
    const int right = cw - mx;

    // Header
    DrawBrandMark(mem, mx, P(23), P(38));
    HFONT fTitle = CreateUiFont(P(22), FW_SEMIBOLD);
    DrawTextIn(mem, L"WinAirplay Settings", RECT{ mx + P(54), P(18), right, P(48) },
               fTitle, kText, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    HFONT fSub = CreateUiFont(P(12), FW_NORMAL);
    DrawTextIn(mem, L"Display scaling and decoding", RECT{ mx + P(54), P(48), right, P(68) },
               fSub, kMuted, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    DrawHLine(mem, mx, right, P(86), RGB(27, 38, 54));

    HFONT fSection = CreateUiFont(P(14), FW_SEMIBOLD);
    HFONT fDesc = CreateUiFont(P(12), FW_NORMAL);
    HFONT fOpt = CreateUiFont(P(13), FW_SEMIBOLD);
    HFONT fOptSub = CreateUiFont(P(11), FW_NORMAL);
    HFONT fNote = CreateUiFont(P(11), FW_NORMAL);

    auto drawOptionRow = [&](RECT r, const std::wstring& name, const std::wstring& detail,
                             const std::wstring& note, bool selected, bool hover) {
        COLORREF fill = selected ? RGB(17, 35, 57) : (hover ? RGB(22, 30, 44) : RGB(14, 20, 31));
        COLORREF border = selected ? kAccent : (hover ? RGB(52, 72, 100) : RGB(31, 43, 61));
        DrawRounded(mem, r, P(10), fill, border, 1);

        int rcx = r.left + P(26);
        int rcy = (r.top + r.bottom) / 2;
        int rad = P(8);
        HPEN ringPen = CreatePen(PS_SOLID, selected ? 2 : 1, selected ? kAccent : RGB(86, 102, 126));
        HGDIOBJ oldPen = SelectObject(mem, ringPen);
        HGDIOBJ oldBrush = SelectObject(mem, GetStockObject(NULL_BRUSH));
        Ellipse(mem, rcx - rad, rcy - rad, rcx + rad + 1, rcy + rad + 1);
        SelectObject(mem, oldBrush);
        SelectObject(mem, oldPen);
        DeleteObject(ringPen);
        if (selected) {
            int ir = P(4);
            HBRUSH dot = CreateSolidBrush(kAccent);
            HGDIOBJ op2 = SelectObject(mem, GetStockObject(NULL_PEN));
            HGDIOBJ ob2 = SelectObject(mem, dot);
            Ellipse(mem, rcx - ir, rcy - ir, rcx + ir + 1, rcy + ir + 1);
            SelectObject(mem, ob2);
            SelectObject(mem, op2);
            DeleteObject(dot);
        }
        DrawTextIn(mem, name,
                   RECT{ r.left + P(48), r.top + P(4), r.right - P(16), r.top + P(24) },
                   fOpt, selected ? kText : RGB(218, 226, 238),
                   DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        DrawTextIn(mem, detail,
                   RECT{ r.left + P(48), r.top + P(23), r.right - P(16), r.top + P(43) },
                   fOptSub, RGB(132, 148, 170), DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        if (!note.empty()) {
            DrawTextIn(mem, note,
                       RECT{ r.right - P(180), r.top + P(8), r.right - P(18), r.top + P(28) },
                       fNote, RGB(115, 136, 162), DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        }
    };

    // Display / fullscreen info strip
    MonitorMetrics mm;
    bool haveMon = QueryMonitor(g_hWnd ? g_hWnd : hwnd, mm);
    int infoY = P(100);
    int infoH = P(50);
    RECT info = { mx, infoY, right, infoY + infoH };
    DrawRounded(mem, info, P(10), RGB(13, 19, 30), RGB(28, 40, 58), 1);
    int ix = info.left + P(18);
    int iy = info.top;
    {
        HPEN ipen = CreatePen(PS_SOLID, 1, RGB(112, 146, 186));
        HGDIOBJ op = SelectObject(mem, ipen);
        HGDIOBJ ob = SelectObject(mem, GetStockObject(NULL_BRUSH));
        RoundRect(mem, ix, iy + P(11), ix + P(24), iy + P(27), P(5), P(5));
        MoveToEx(mem, ix + P(12), iy + P(27), nullptr);
        LineTo(mem, ix + P(12), iy + P(33));
        MoveToEx(mem, ix + P(6), iy + P(33), nullptr);
        LineTo(mem, ix + P(18), iy + P(33));
        SelectObject(mem, ob);
        SelectObject(mem, op);
        DeleteObject(ipen);
    }
    HFONT fInfoTitle = CreateUiFont(P(12), FW_SEMIBOLD);
    HFONT fInfoSub = CreateUiFont(P(11), FW_NORMAL);
    std::wstring monLabel = haveMon ? mm.label : L"display";
    int monW = haveMon ? mm.modeW : GetSystemMetrics(SM_CXSCREEN);
    int monH = haveMon ? mm.modeH : GetSystemMetrics(SM_CYSCREEN);
    std::wstring infoLine = L"Uses " + monLabel + L" at " + std::to_wstring(monW) +
                            L" × " + std::to_wstring(monH) + L" when fullscreen";
    DrawTextIn(mem, L"Fullscreen resolution",
               RECT{ info.left + P(52), info.top + P(7), info.right - P(18), info.top + P(25) },
               fInfoTitle, RGB(225, 233, 244), DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    DrawTextIn(mem, infoLine,
               RECT{ info.left + P(52), info.top + P(25), info.right - P(18), info.top + P(43) },
               fInfoSub, kMuted, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    const int rowH = P(46);
    const int gap = P(6);

    // Display scaling (HiDPI) section
    DrawTextIn(mem, L"Display scaling (HiDPI)", RECT{ mx, P(166), right, P(188) },
               fSection, kText, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    DrawTextIn(mem, L"Retina emulation adds scaled HiDPI modes (1600×900, 1280×720) to macOS Displays.",
               RECT{ mx, P(188), right, P(208) }, fDesc, kMuted,
               DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    int y = P(216);
    for (int i = 0; i < 2; i++) {
        RECT r = { mx, y, right, y + rowH };
        g_settingsDisplayRects[i] = r;
        std::wstring name = (i == 0) ? L"HiDPI Retina (3200 × 1800)" : L"Native display";
        std::wstring detail = (i == 0)
            ? L"13-inch Retina panel (287 × 162 mm); Mac offers scaled UI modes"
            : L"Original mirroring at the Windows display's pixel resolution";
        std::wstring note = (i == 0) ? L"Recommended" : L"Classic";
        drawOptionRow(r, name, detail, note,
                      i == g_settingsPendingDisplay, i == g_settingsHoverDisplay);
        y += rowH + gap;
    }

    // Decode section
    DrawTextIn(mem, L"Video decoding", RECT{ mx, P(330), right, P(352) },
               fSection, kText, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    DrawTextIn(mem, L"Hardware decodes on the GPU with zero-copy textures and falls back to software.",
               RECT{ mx, P(352), right, P(372) }, fDesc, kMuted,
               DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    y = P(380);
    for (int i = 0; i < 2; i++) {
        RECT r = { mx, y, right, y + rowH };
        g_settingsDecodeRects[i] = r;
        std::wstring name = (i == 0) ? L"Hardware (D3D11VA)" : L"Software";
        std::wstring detail = (i == 0)
            ? L"GPU decoding with zero-copy textures; automatic software fallback"
            : L"CPU decoding with ffmpeg; compatibility mode";
        std::wstring note = (i == 0) ? L"Default" : L"Compatibility";
        drawOptionRow(r, name, detail, note,
                      i == g_settingsPendingDecode, i == g_settingsHoverDecode);
        y += rowH + gap;
    }

    // Footer
    DrawHLine(mem, mx, right, P(494), RGB(26, 36, 51));
    int btnH = P(40);
    int btnY = P(512);
    HFONT fBtn = CreateUiFont(P(12), FW_SEMIBOLD);
    HFONT fHint = CreateUiFont(P(11), FW_NORMAL);

    RECT apply = { right - P(148), btnY, right, btnY + btnH };
    g_settingsApplyRect = apply;
    DrawRounded(mem, apply, P(9), g_settingsHoverBtn == 1 ? RGB(105, 190, 255) : kAccent,
                RGB(105, 190, 255), 0);
    DrawTextIn(mem, L"Apply changes", apply, fBtn, RGB(7, 17, 30),
               DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    RECT cancel = { apply.left - P(10) - P(96), btnY, apply.left - P(10), btnY + btnH };
    g_settingsCancelRect = cancel;
    DrawRounded(mem, cancel, P(9),
                g_settingsHoverBtn == 2 ? RGB(27, 37, 53) : RGB(17, 24, 36),
                g_settingsHoverBtn == 2 ? RGB(62, 84, 114) : RGB(40, 54, 76), 1);
    DrawTextIn(mem, L"Cancel", cancel, fBtn, RGB(216, 225, 238),
               DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    DrawTextIn(mem, L"Display and decode changes apply on the next connection.",
               RECT{ mx, btnY, cancel.left - P(12), btnY + btnH },
               fHint, RGB(111, 128, 150), DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    DeleteObject(fTitle); DeleteObject(fSub); DeleteObject(fSection); DeleteObject(fDesc);
    DeleteObject(fOpt); DeleteObject(fOptSub); DeleteObject(fNote);
    DeleteObject(fInfoTitle); DeleteObject(fInfoSub);
    DeleteObject(fBtn); DeleteObject(fHint);
}

static void ApplySettingsFromWindow(HWND hwnd) {
    ApplyDisplayMode(g_settingsPendingDisplay == 0 ? 1 : 0, true);
    ApplyDecodeMode(g_settingsPendingDecode, true);
    if (g_hWnd) InvalidateRect(g_hWnd, nullptr, FALSE);
    DestroyWindow(hwnd);
}

LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        PaintSettingsWindow(hwnd, hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_MOUSEMOVE: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        int disp = -1, dec = -1;
        int btn = SettingsHitTest(pt, &disp, &dec);
        if (disp != g_settingsHoverDisplay || dec != g_settingsHoverDecode || btn != g_settingsHoverBtn) {
            g_settingsHoverDisplay = disp;
            g_settingsHoverDecode = dec;
            g_settingsHoverBtn = btn;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (!g_settingsTracking) {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            g_settingsTracking = true;
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        g_settingsTracking = false;
        if (g_settingsHoverDisplay != -1 || g_settingsHoverDecode != -1 || g_settingsHoverBtn != 0) {
            g_settingsHoverDisplay = -1;
            g_settingsHoverDecode = -1;
            g_settingsHoverBtn = 0;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            POINT pt;
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            int disp = -1, dec = -1;
            int btn = SettingsHitTest(pt, &disp, &dec);
            if (btn != 0 || disp >= 0 || dec >= 0) {
                SetCursor(LoadCursor(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        break;

    case WM_LBUTTONUP: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        int disp = -1, dec = -1;
        int btn = SettingsHitTest(pt, &disp, &dec);
        if (btn == 1) {
            ApplySettingsFromWindow(hwnd);
            return 0;
        }
        if (btn == 2) {
            DestroyWindow(hwnd);
            return 0;
        }
        bool changed = false;
        if (disp >= 0 && disp < 2 && disp != g_settingsPendingDisplay) {
            g_settingsPendingDisplay = disp;
            changed = true;
        } else if (dec >= 0 && dec < 2 && dec != g_settingsPendingDecode) {
            g_settingsPendingDecode = dec;
            changed = true;
        }
        if (changed) InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) { DestroyWindow(hwnd); return 0; }
        if (wParam == VK_RETURN) { ApplySettingsFromWindow(hwnd); return 0; }
        return 0;

    case WM_DPICHANGED: {
        RECT* suggested = (RECT*)lParam;
        if (suggested) {
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left, suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        g_settingsHwnd = nullptr;
        g_settingsTracking = false;
        g_settingsHoverDisplay = -1;
        g_settingsHoverDecode = -1;
        g_settingsHoverBtn = 0;
        return 0;

    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void OpenSettingsWindow(HWND parent) {
    if (g_settingsHwnd && IsWindow(g_settingsHwnd)) {
        ShowWindow(g_settingsHwnd, SW_SHOW);
        SetForegroundWindow(g_settingsHwnd);
        return;
    }
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW sc = {};
        sc.cbSize = sizeof(sc);
        sc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
        sc.lpfnWndProc = SettingsWndProc;
        sc.hInstance = g_hInstance;
        sc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        sc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
        sc.lpszClassName = L"WinAirplaySettings";
        sc.hIcon = g_iconLarge;
        sc.hIconSm = g_iconSmall;
        if (!RegisterClassExW(&sc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            LOG_WARN("UI: failed to register settings window class (%lu)", GetLastError());
            return;
        }
        registered = true;
    }

    g_settingsPendingDecode = (g_decodeMode == 1) ? 1 : 0;
    // Display-mode rows are ordered: 0 = HiDPI Retina, 1 = Native display.
    g_settingsPendingDisplay = (g_hiDpiMode == 1) ? 0 : 1;
    g_settingsHoverDisplay = -1;
    g_settingsHoverDecode = -1;
    g_settingsHoverBtn = 0;
    g_settingsTracking = false;
    memset(g_settingsDisplayRects, 0, sizeof(g_settingsDisplayRects));
    memset(g_settingsDecodeRects, 0, sizeof(g_settingsDecodeRects));
    g_settingsApplyRect = {};
    g_settingsCancelRect = {};

    int dpi = GetWindowDpiSafe(parent);
    RECT rc = { 0, 0, MulDiv(640, dpi, 96), MulDiv(576, dpi, 96) };
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    AdjustWindowRectEx(&rc, style, FALSE, 0);
    int winW = rc.right - rc.left;
    int winH = rc.bottom - rc.top;

    int x = CW_USEDEFAULT, y = CW_USEDEFAULT;
    MonitorMetrics mm;
    if (QueryMonitor(parent, mm)) {
        RECT pr = mm.work;
        if (parent && IsWindowVisible(parent)) GetWindowRect(parent, &pr);
        int workW = mm.work.right - mm.work.left;
        int workH = mm.work.bottom - mm.work.top;
        x = pr.left + ((pr.right - pr.left) - winW) / 2;
        y = pr.top + ((pr.bottom - pr.top) - winH) / 2;
        if (x < mm.work.left) x = mm.work.left;
        if (y < mm.work.top) y = mm.work.top;
        if (x + winW > mm.work.right) x = mm.work.right - winW;
        if (y + winH > mm.work.bottom) y = mm.work.bottom - winH;
    }

    g_settingsHwnd = CreateWindowExW(0, L"WinAirplaySettings", L"WinAirplay Settings",
                                     style, x, y, winW, winH, parent, nullptr,
                                     g_hInstance, nullptr);
    if (!g_settingsHwnd) {
        LOG_WARN("UI: failed to create settings window (%lu)", GetLastError());
        return;
    }
    BOOL dark = TRUE;
    if (FAILED(DwmSetWindowAttribute(g_settingsHwnd, 20, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(g_settingsHwnd, 19, &dark, sizeof(dark));
    }
    if (g_iconLarge) SendMessageW(g_settingsHwnd, WM_SETICON, ICON_BIG, (LPARAM)g_iconLarge);
    if (g_iconSmall) SendMessageW(g_settingsHwnd, WM_SETICON, ICON_SMALL, (LPARAM)g_iconSmall);
    ShowWindow(g_settingsHwnd, SW_SHOW);
    UpdateWindow(g_settingsHwnd);
    SetForegroundWindow(g_settingsHwnd);
}

// ---------- Main window waiting screen ----------
static void PaintMainWindow(HWND hwnd, HDC hdc) {
    RECT client;
    GetClientRect(hwnd, &client);
    int cw = client.right;
    int ch = client.bottom;
    if (cw <= 4 || ch <= 4) return;
    int dpi = GetWindowDpiSafe(hwnd);
    auto P = [dpi](int v) { return MulDiv(v, dpi, 96); };

    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
    HGDIOBJ oldBmp = SelectObject(mem, bmp);

    auto c16 = [](int v) -> COLOR16 { return (COLOR16)(v * 257); };
    TRIVERTEX vx[2] = {
        { 0, 0, c16(14), c16(19), c16(30), 0 },
        { cw, ch, c16(7), c16(9), c16(15), 0 },
    };
    GRADIENT_RECT gr = { 0, 1 };
    GradientFill(mem, vx, 2, &gr, 1, GRADIENT_FILL_RECT_V);

    bool compact = (cw < P(900) || ch < P(560));

    // Top bar
    int markSize = P(compact ? 30 : 38);
    int markX = P(28);
    int markY = P(compact ? 18 : 24);
    DrawBrandMark(mem, markX, markY, markSize);
    HFONT fBrand = CreateUiFont(P(compact ? 16 : 18), FW_SEMIBOLD);
    DrawTextIn(mem, L"WinAirplay",
               RECT{ markX + markSize + P(11), markY - P(2), cw - P(160), markY + markSize + P(2) },
               fBrand, kText, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    int spW = P(compact ? 94 : 108);
    int spH = P(compact ? 30 : 34);
    RECT spR = { cw - P(28) - spW, markY + (markSize - spH) / 2,
                 cw - P(28), markY + (markSize - spH) / 2 + spH };
    g_mainSettingsRect = spR;
    DrawRounded(mem, spR, spH / 2,
                g_mainSettingsHover ? RGB(28, 41, 62) : RGB(17, 24, 38),
                g_mainSettingsHover ? RGB(82, 116, 160) : RGB(42, 58, 82), 1);
    HFONT fSet = CreateUiFont(P(compact ? 11 : 12), FW_SEMIBOLD);
    DrawTextIn(mem, L"Settings", spR, fSet,
               g_mainSettingsHover ? kText : RGB(214, 225, 240),
               DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    // Panel geometry
    int panelX, panelY, panelW, panelH;
    if (compact) {
        panelX = P(24);
        panelW = cw - 2 * panelX;
        panelY = P(66);
        panelH = ch - panelY - P(38);
        if (panelH < P(150)) panelH = ch - panelY - P(10);
    } else {
        panelW = std::min(P(900), cw - P(80));
        panelH = std::min(P(376), ch - P(80) - P(30));
        if (panelH < P(300)) panelH = P(300);
        panelX = (cw - panelW) / 2;
        int top = P(84);
        int bottom = ch - P(42);
        panelY = top + std::max(0, (bottom - top - panelH) / 2);
    }
    RECT panel = { panelX, panelY, panelX + panelW, panelY + panelH };
    DrawRounded(mem, panel, P(18), RGB(13, 18, 28), RGB(32, 45, 65), 1);

    std::string pinStr = g_server ? g_server->GetPairingPIN() : std::string();
    std::wstring pinW = FormatPin(pinStr);
    if (pinW.empty()) pinW = L"----";
    std::wstring addr = L"Listening on " + std::wstring(g_localIP.begin(), g_localIP.end()) + L":7000";

    if (compact) {
        int lx = panel.left + P(22);
        int rx = panel.right - P(22);
        int y = panel.top + P(16);

        // Status
        int dcx = lx + P(5);
        int dcy = y + P(10);
        HPEN ring = CreatePen(PS_SOLID, 1, RGB(43, 111, 166));
        HGDIOBJ op = SelectObject(mem, ring);
        HGDIOBJ ob = SelectObject(mem, GetStockObject(NULL_BRUSH));
        Ellipse(mem, dcx - P(7), dcy - P(7), dcx + P(7) + 1, dcy + P(7) + 1);
        SelectObject(mem, ob);
        HBRUSH db = CreateSolidBrush(kAccent);
        SelectObject(mem, db);
        SelectObject(mem, GetStockObject(NULL_PEN));
        Ellipse(mem, dcx - P(3), dcy - P(3), dcx + P(3) + 1, dcy + P(3) + 1);
        SelectObject(mem, op);
        SelectObject(mem, GetStockObject(NULL_BRUSH));
        DeleteObject(db);
        DeleteObject(ring);
        HFONT fStatus = CreateUiFont(P(12), FW_SEMIBOLD);
        DrawTextIn(mem, L"Ready for connection",
                   RECT{ lx + P(18), y, rx, y + P(20) }, fStatus, RGB(116, 190, 250),
                   DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        y += P(22);

        HFONT fHead = CreateUiFont(P(24), FW_SEMIBOLD);
        DrawTextIn(mem, L"Mirror your Mac or iPad",
                   RECT{ lx, y, rx, y + P(32) }, fHead, kText,
                   DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        y += P(36);

        HFONT fStep = CreateUiFont(P(12), FW_NORMAL);
        HFONT fNum = CreateUiFont(P(8), FW_BOLD);
        const wchar_t* steps[2] = {
            L"Open Control Center and choose Screen Mirroring.",
            L"Pick WinAirplay from the list."
        };
        int rowH = P(20);
        for (int i = 0; i < 2; i++) {
            int cy = y + i * P(22);
            int ccx = lx + P(8);
            int ccy = cy + rowH / 2;
            DrawRounded(mem, RECT{ ccx - P(8), ccy - P(8), ccx + P(8), ccy + P(8) }, P(8),
                        RGB(19, 45, 72), RGB(41, 92, 142), 1);
            DrawTextIn(mem, std::to_wstring(i + 1),
                       RECT{ ccx - P(8), ccy - P(8), ccx + P(8) + 1, ccy + P(8) + 1 },
                       fNum, RGB(137, 205, 255), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            DrawTextIn(mem, steps[i],
                       RECT{ lx + P(24), cy, rx, cy + rowH }, fStep, RGB(203, 215, 232),
                       DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        }

        // Bottom row: PIN on the left, address on the right
        int rowTop = panel.bottom - P(44);
        HFONT fSmall = CreateUiFont(P(11), FW_SEMIBOLD);
        DrawTextIn(mem, L"Pairing PIN",
                   RECT{ lx, rowTop, lx + P(160), rowTop + P(16) }, fSmall, RGB(142, 162, 186),
                   DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        HFONT fPin = CreateUiFont(P(26), FW_BOLD, true);
        DrawTextIn(mem, pinW,
                   RECT{ lx - P(2), rowTop + P(13), lx + P(230), rowTop + P(44) }, fPin, kPin,
                   DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        HFONT fAddr = CreateUiFont(P(11), FW_NORMAL);
        DrawTextIn(mem, addr,
                   RECT{ rx - P(300), rowTop + P(16), rx, rowTop + P(40) }, fAddr,
                   RGB(122, 141, 166), DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

        DeleteObject(fStatus); DeleteObject(fHead); DeleteObject(fStep);
        DeleteObject(fNum); DeleteObject(fSmall); DeleteObject(fPin); DeleteObject(fAddr);
    } else {
        // Left column
        int lx = panel.left + P(40);
        int rightCardW = P(276);
        int colRight = panel.right - P(28) - rightCardW - P(28);
        int y = panel.top + P(34);

        int dcx = lx + P(5);
        int dcy = y + P(10);
        HPEN ring = CreatePen(PS_SOLID, 1, RGB(43, 111, 166));
        HGDIOBJ op = SelectObject(mem, ring);
        HGDIOBJ ob = SelectObject(mem, GetStockObject(NULL_BRUSH));
        Ellipse(mem, dcx - P(8), dcy - P(8), dcx + P(8) + 1, dcy + P(8) + 1);
        SelectObject(mem, ob);
        HBRUSH db = CreateSolidBrush(kAccent);
        SelectObject(mem, db);
        SelectObject(mem, GetStockObject(NULL_PEN));
        Ellipse(mem, dcx - P(4), dcy - P(4), dcx + P(4) + 1, dcy + P(4) + 1);
        SelectObject(mem, op);
        SelectObject(mem, GetStockObject(NULL_BRUSH));
        DeleteObject(db);
        DeleteObject(ring);
        HFONT fStatus = CreateUiFont(P(13), FW_SEMIBOLD);
        DrawTextIn(mem, L"Ready for connection",
                   RECT{ lx + P(22), y, colRight, y + P(20) }, fStatus, RGB(116, 190, 250),
                   DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        y += P(34);

        HFONT fHead = CreateUiFont(P(38), FW_SEMIBOLD);
        RECT hr = { lx, y, colRight, y + P(46) };
        DrawTextIn(mem, L"Mirror your Mac", hr, fHead, kText,
                   DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        hr.top += P(46);
        hr.bottom += P(46);
        DrawTextIn(mem, L"or iPad to this PC.", hr, fHead, kText,
                   DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        y += P(104);

        HFONT fStep = CreateUiFont(P(14), FW_NORMAL);
        HFONT fNum = CreateUiFont(P(10), FW_BOLD);
        const wchar_t* steps[3] = {
            L"Open Control Center and choose Screen Mirroring.",
            L"Pick WinAirplay from the list.",
            L"Your screen appears here automatically."
        };
        int rowH = P(26);
        for (int i = 0; i < 3; i++) {
            int cy = y + i * P(31);
            int ccx = lx + P(10);
            int ccy = cy + rowH / 2;
            DrawRounded(mem, RECT{ ccx - P(10), ccy - P(10), ccx + P(10), ccy + P(10) }, P(10),
                        RGB(19, 45, 72), RGB(41, 92, 142), 1);
            DrawTextIn(mem, std::to_wstring(i + 1),
                       RECT{ ccx - P(10), ccy - P(10), ccx + P(10) + 1, ccy + P(10) + 1 },
                       fNum, RGB(137, 205, 255), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            DrawTextIn(mem, steps[i],
                       RECT{ lx + P(30), cy, colRight, cy + rowH }, fStep, RGB(203, 215, 232),
                       DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        }

        // Address at bottom of left column
        HFONT fAddr = CreateUiFont(P(12), FW_NORMAL);
        int arTop = panel.bottom - P(48);
        int arMid = arTop + P(12);
        HBRUSH ab = CreateSolidBrush(RGB(100, 126, 160));
        HGDIOBJ ob2 = SelectObject(mem, ab);
        HGDIOBJ op2 = SelectObject(mem, GetStockObject(NULL_PEN));
        Ellipse(mem, lx, arMid - P(2), lx + P(4) + 1, arMid + P(2) + 1);
        SelectObject(mem, ob2);
        SelectObject(mem, op2);
        DeleteObject(ab);
        DrawTextIn(mem, addr,
                   RECT{ lx + P(14), arTop, colRight, arTop + P(24) }, fAddr,
                   RGB(122, 141, 166), DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        // Right column: PIN card
        int pinX = panel.right - P(28) - rightCardW;
        int pinY = panel.top + P(28);
        RECT pin = { pinX, pinY, pinX + rightCardW, pinY + panelH - P(56) };
        DrawRounded(mem, pin, P(14), RGB(17, 24, 38), RGB(40, 56, 80), 1);

        HFONT fPinLabel = CreateUiFont(P(12), FW_SEMIBOLD);
        DrawTextIn(mem, L"Pairing PIN",
                   RECT{ pin.left + P(16), pin.top + P(52), pin.right - P(16), pin.top + P(72) },
                   fPinLabel, RGB(147, 166, 192), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        HFONT fPinCap = CreateUiFont(P(11), FW_NORMAL);
        DrawTextIn(mem, L"If your device asks for a code",
                   RECT{ pin.left + P(12), pin.top + P(73), pin.right - P(12), pin.top + P(93) },
                   fPinCap, RGB(111, 130, 156), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        HFONT fPin = CreateUiFont(P(44), FW_BOLD, true);
        DrawTextIn(mem, pinW,
                   RECT{ pin.left + P(8), pin.top + P(116), pin.right - P(8), pin.top + P(198) },
                   fPin, kPin, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        DrawHLine(mem, pin.left + P(28), pin.right - P(28), pin.top + P(220), RGB(31, 45, 65));
        HFONT fPinFoot = CreateUiFont(P(11), FW_NORMAL);
        std::wstring foot = pinStr.empty() ? L"Pairing PIN is not set" : L"Encrypted AirPlay pairing";
        DrawTextIn(mem, foot,
                   RECT{ pin.left + P(12), pin.top + P(240), pin.right - P(12), pin.top + P(264) },
                   fPinFoot, RGB(122, 144, 174), DT_CENTER | DT_VCENTER | DT_SINGLELINE);

        DeleteObject(fStatus); DeleteObject(fHead); DeleteObject(fStep); DeleteObject(fNum);
        DeleteObject(fAddr); DeleteObject(fPinLabel); DeleteObject(fPinCap);
        DeleteObject(fPin); DeleteObject(fPinFoot);
    }

    // Footer hints
    HFONT fHint = CreateUiFont(P(11), FW_NORMAL);
    std::wstring hint = L"F11  Fullscreen      Ctrl+,  Settings      Right-click  More options";
    DrawTextIn(mem, hint,
               RECT{ P(28), ch - P(28), cw - P(28), ch - P(8) }, fHint, RGB(100, 118, 142),
               DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    DeleteObject(fBrand);
    DeleteObject(fSet);
    DeleteObject(fHint);
}

// Paint the welcome page into a top-down BGRA buffer using the same GDI
// renderer as the window, so it can be presented through the D3D swap chain.
static bool RenderWelcomeToBGRA(int width, int height, std::vector<uint8_t>& out) {
    if (!g_hWnd || width <= 0 || height <= 0) return false;
    HDC screen = GetDC(nullptr);
    if (!screen) return false;
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!mem || !bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        if (mem) DeleteDC(mem);
        ReleaseDC(nullptr, screen);
        return false;
    }
    HGDIOBJ old = SelectObject(mem, bmp);
    PaintMainWindow(g_hWnd, mem);
    GdiFlush();
    out.resize((size_t)width * height * 4);
    memcpy(out.data(), bits, out.size());
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    return true;
}

static void PresentWelcomePage() {
    if (!g_hWnd || !g_server) return;
    if (g_server->GetRenderer()->HasVideo()) return;
    RECT cr = {};
    GetClientRect(g_hWnd, &cr);
    int w = cr.right - cr.left;
    int h = cr.bottom - cr.top;
    if (w <= 0 || h <= 0) return;
    std::vector<uint8_t> pixels;
    if (!RenderWelcomeToBGRA(w, h, pixels)) return;
    g_server->GetRenderer()->PresentImageBGRA(pixels.data(), w, h);
}

// ---------- Main window procedure ----------
LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_msgTaskbarCreated && msg == g_msgTaskbarCreated) {
        CreateTrayIcon(hwnd);
        return 0;
    }
    switch (msg) {
    case WM_CLOSE:
        if (g_fullscreen) {
            ExitFullscreen();
        } else {
            ShowWindow(hwnd, SW_HIDE); // keep receiving in the tray
        }
        return 0;

    case WM_DESTROY:
        g_running = false;
        PostQuitMessage(0);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize.x = 640;
        mmi->ptMinTrackSize.y = 360;
        return 0;
    }

    case WM_SIZE:
        if (g_server && wParam != SIZE_MINIMIZED) {
            int width = LOWORD(lParam);
            int height = HIWORD(lParam);
            if (width > 0 && height > 0) {
                g_server->GetRenderer()->Resize(width, height);
                if (!g_server->GetRenderer()->HasVideo()) {
                    InvalidateRect(hwnd, nullptr, FALSE);
                    PostMessageW(hwnd, WM_APP_REFRESH_WELCOME, 0, 0);
                }
            }
        }
        return 0;

    case WM_SHOWWINDOW:
        if (wParam && g_server && !g_server->GetRenderer()->HasVideo()) {
            InvalidateRect(hwnd, nullptr, FALSE);
            PostMessageW(hwnd, WM_APP_REFRESH_WELCOME, 0, 0);
        }
        return 0;

    case WM_APP_REFRESH_WELCOME:
        PresentWelcomePage();
        return 0;

    case WM_DPICHANGED: {
        RECT* suggested = (RECT*)lParam;
        if (suggested && !g_fullscreen) {
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left, suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_DISPLAYCHANGE:
        if (g_fullscreen && g_hWnd) {
            MonitorMetrics mm;
            if (QueryMonitor(hwnd, mm)) {
                SetWindowPos(hwnd, HWND_TOP, mm.rect.left, mm.rect.top,
                             mm.rect.right - mm.rect.left, mm.rect.bottom - mm.rect.top,
                             SWP_FRAMECHANGED | SWP_SHOWWINDOW);
            }
        }
        return 0;

    case WM_KEYDOWN:
        switch (wParam) {
        case VK_ESCAPE:
            if (g_fullscreen) ExitFullscreen();
            else ShowWindow(hwnd, SW_HIDE);
            return 0;
        case VK_F11:
            ToggleFullscreenWindow();
            return 0;
        case VK_OEM_COMMA:
            if (GetKeyState(VK_CONTROL) & 0x8000) {
                OpenSettingsWindow(hwnd);
                return 0;
            }
            break;
        }
        break;

    case WM_SYSKEYDOWN:
        if (wParam == VK_F11 || (wParam == VK_RETURN && (GetKeyState(VK_MENU) & 0x8000))) {
            ToggleFullscreenWindow();
            return 0;
        }
        break;

    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE) {
            CancelCursorHideTimer(hwnd, true);
        } else if (g_fullscreen) {
            RevealFullscreenCursor(hwnd);
        }
        return 0;

    case WM_MOUSEMOVE: {
        if (g_fullscreen) RevealFullscreenCursor(hwnd);
        bool video = g_server && g_server->GetRenderer()->HasVideo();
        if (!video && !g_fullscreen) {
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            bool hover = PtInRect(&g_mainSettingsRect, pt) != FALSE;
            if (hover != g_mainSettingsHover) {
                g_mainSettingsHover = hover;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            if (!g_mainTracking) {
                TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                g_mainTracking = true;
            }
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        g_mainTracking = false;
        if (g_mainSettingsHover) {
            g_mainSettingsHover = false;
            if (!(g_server && g_server->GetRenderer()->HasVideo())) {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return 0;

    case WM_SETCURSOR:
        if (g_fullscreen && LOWORD(lParam) == HTCLIENT) {
            SetCursor(g_cursorHidden ? nullptr : LoadCursor(nullptr, IDC_ARROW));
            return TRUE;
        }
        if (LOWORD(lParam) == HTCLIENT && !g_fullscreen &&
            !(g_server && g_server->GetRenderer()->HasVideo())) {
            POINT pt;
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            if (PtInRect(&g_mainSettingsRect, pt)) {
                SetCursor(LoadCursor(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_TIMER:
        if (wParam == IDT_CURSOR_HIDE) {
            KillTimer(hwnd, IDT_CURSOR_HIDE);
            if (g_fullscreen && !g_cursorHidden) {
                POINT pt;
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                RECT cr;
                GetClientRect(hwnd, &cr);
                if (PtInRect(&cr, pt)) {
                    g_cursorHidden = true;
                    SetCursor(nullptr);
                    LOG_INFO("UI: fullscreen cursor hidden after 5s idle");
                }
            }
            return 0;
        }
        break;

    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
        if (g_fullscreen) RevealFullscreenCursor(hwnd);
        break;

    case WM_MBUTTONUP:
    case WM_RBUTTONUP:
        if (g_fullscreen) RevealFullscreenCursor(hwnd);
        break;

    case WM_LBUTTONUP:
        if (g_fullscreen) RevealFullscreenCursor(hwnd);
        if (!(g_server && g_server->GetRenderer()->HasVideo())) {
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            if (PtInRect(&g_mainSettingsRect, pt)) {
                OpenSettingsWindow(hwnd);
                return 0;
            }
        }
        return 0;

    case WM_LBUTTONDBLCLK:
        if (g_fullscreen) RevealFullscreenCursor(hwnd);
        if (g_server && g_server->GetRenderer()->HasVideo()) {
            ToggleFullscreenWindow();
        }
        return 0;

    case WM_CONTEXTMENU: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (pt.x == -1 && pt.y == -1) GetCursorPos(&pt);
        ShowAppMenu(hwnd, pt, false);
        return 0;
    }

    case WM_TRAYICON: {
        UINT ev = LOWORD(lParam);
        if (ev == WM_LBUTTONDBLCLK || ev == WM_LBUTTONUP) {
            RestoreMainWindow(hwnd);
        } else if (ev == WM_RBUTTONUP) {
            POINT pt;
            GetCursorPos(&pt);
            ShowAppMenu(hwnd, pt, true);
        }
        return 0;
    }

    case WM_COMMAND: {
        UINT id = LOWORD(wParam);
        switch (id) {
        case ID_TRAY_SHOW:
            RestoreMainWindow(hwnd);
            return 0;
        case IDM_SETTINGS:
            OpenSettingsWindow(hwnd);
            return 0;
        case IDM_FULLSCREEN:
            ToggleFullscreenWindow();
            return 0;
        case IDM_MINIMIZE:
            if (g_fullscreen) ExitFullscreen();
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        case IDM_EXIT:
            RequestExit(hwnd);
            return 0;
        }
        break;
    }

    case WM_SYSCOMMAND:
        if (wParam == SC_RESTORE) {
            RestoreMainWindow(hwnd);
            return 0;
        }
        break;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        if (g_server && g_server->GetRenderer()->HasVideo()) {
            EndPaint(hwnd, &ps);
            return 0;
        }
        PaintMainWindow(hwnd, hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }

    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                    PWSTR pCmdLine, int nCmdShow) {
    UNREFERENCED_PARAMETER(hPrevInstance);
    UNREFERENCED_PARAMETER(pCmdLine);

    // Allocate console for logging and interface selection
    AllocConsole();
    FILE* fp;
    freopen_s(&fp, "CONOUT$", "w", stdout);
    freopen_s(&fp, "CONOUT$", "w", stderr);
    freopen_s(&fp, "CONIN$", "r", stdin);
    SetConsoleTitleA("WinAirplay - Console");
    SetConsoleOutputCP(CP_UTF8);

    // Also log to file for debugging (shared so the log can be tailed while running)
    FILE* logFile = _fsopen("winairplay.log", "w", _SH_DENYNO);
    if (logFile) {
        // Buffered: critical receive/present threads must never block on disk I/O.
        // The main loop flushes periodically so winairplay.log stays readable.
        setvbuf(logFile, nullptr, _IOFBF, 256 * 1024);
        SetLogFile(logFile);
    }

    // Command line: --ip=X.X.X.X --pin=NNNN --display=retina|native --decode=hardware|software --headless
    std::string cmdLineIp;
    std::string cmdLinePin;
    int cmdLineDecode = -1;
    int cmdLineDisplay = -1;
    bool headless = false;
    {
        int argc;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv) {
            for (int i = 1; i < argc; i++) {
                std::wstring arg(argv[i]);
                if (arg.find(L"--ip=") == 0) {
                    cmdLineIp = std::string(arg.begin() + 5, arg.end());
                } else if (arg.find(L"--pin=") == 0) {
                    cmdLinePin = std::string(arg.begin() + 6, arg.end());
                } else if (arg.find(L"--display=") == 0) {
                    std::wstring v = arg.substr(10);
                    for (auto& c : v) c = (wchar_t)towlower(c);
                    cmdLineDisplay = (v == L"native") ? 0 : 1;
                } else if (arg.find(L"--decode=") == 0) {
                    std::wstring v = arg.substr(9);
                    for (auto& c : v) c = (wchar_t)towlower(c);
                    cmdLineDecode = (v == L"software") ? 1 : 0;
                } else if (arg == L"--headless") {
                    headless = true;
                }
            }
            LocalFree(argv);
        }
    }
    g_hInstance = hInstance;

    // Enable DPI awareness
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);

    // Enumerate network interfaces and let the user select one if needed
    std::string localIP;
    std::string macAddr;
    {
        ULONG bufLen = sizeof(IP_ADAPTER_INFO);
        std::vector<uint8_t> buf(bufLen);
        PIP_ADAPTER_INFO pInfo = (PIP_ADAPTER_INFO)buf.data();

        if (GetAdaptersInfo(pInfo, &bufLen) == ERROR_BUFFER_OVERFLOW) {
            buf.resize(bufLen);
            pInfo = (PIP_ADAPTER_INFO)buf.data();
        }

        struct NetInterface {
            std::string name;
            std::string ip;
            std::string mac;
            DWORD type;
        };
        std::vector<NetInterface> interfaces;

        if (GetAdaptersInfo(pInfo, &bufLen) == NO_ERROR) {
            PIP_ADAPTER_INFO p = pInfo;
            while (p) {
                if (p->IpAddressList.IpAddress.String[0] != '\0') {
                    NetInterface ni;
                    ni.name = p->Description;
                    ni.ip = p->IpAddressList.IpAddress.String;
                    char mac[18];
                    snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                        p->Address[0], p->Address[1], p->Address[2],
                        p->Address[3], p->Address[4], p->Address[5]);
                    ni.mac = mac;
                    ni.type = p->Type;
                    if (ni.ip != "0.0.0.0" && ni.ip != "127.0.0.1") {
                        interfaces.push_back(ni);
                    }
                }
                p = p->Next;
            }
        }

        if (!cmdLineIp.empty()) {
            for (auto& ni : interfaces) {
                if (ni.ip == cmdLineIp) {
                    localIP = ni.ip;
                    macAddr = ni.mac;
                    printf("Using interface: %s (%s)\n", ni.name.c_str(), localIP.c_str());
                    break;
                }
            }
        }

        if (localIP.empty()) {
            printf("\n============================================\n");
            printf("  WinAirplay - AirPlay Receiver for Windows\n");
            printf("============================================\n\n");
            printf("Available network interfaces:\n\n");
            for (size_t i = 0; i < interfaces.size(); i++) {
                printf("  [%zu] %-36s  IP: %-16s  MAC: %s\n",
                       i + 1, interfaces[i].name.c_str(),
                       interfaces[i].ip.c_str(), interfaces[i].mac.c_str());
            }
            printf("\nSelect interface [1-%zu] (default=1): ", interfaces.size());
            int choice = 1;
            if (interfaces.size() > 1) {
                char input[64] = {};
                if (fgets(input, sizeof(input), stdin) && input[0] >= '1' && input[0] <= '9') {
                    choice = atoi(input);
                    if (choice < 1 || choice > (int)interfaces.size()) choice = 1;
                }
            }
            localIP = interfaces[choice - 1].ip;
            macAddr = interfaces[choice - 1].mac;
        }

        printf("\n>> Broadcasting on: %s (MAC: %s)\n", localIP.c_str(), macAddr.c_str());
        printf(">> RTSP server will listen on port 7000\n\n");
    }

    // Headless console mode (protocol testing, no window / renderer)
    if (headless) {
        LOG_INFO("Running in headless mode (no window/renderer)");
        g_server = new AirplayServer();
        if (!cmdLinePin.empty()) g_server->SetPairingPIN(cmdLinePin);
        if (!g_server->Start(7000, localIP)) {
            LOG_ERROR("Failed to start headless server");
            delete g_server;
            g_server = nullptr;
            WSACleanup();
            return 1;
        }
        LOG_INFO("Headless server running on %s. Press Ctrl+C or terminate process to stop.", localIP.c_str());

        g_mdns = new MDNSAdvertiser();
        MDNSConfig mdnsConfig;
        mdnsConfig.deviceName = "WinAirplay";
        mdnsConfig.macAddress = kAirPlayAccessoryMac;
        mdnsConfig.localIP = localIP;
        mdnsConfig.airplayPort = 7000;
        mdnsConfig.raopPort = 7001;
        mdnsConfig.publicKeyHex = g_server->GetHAPPublicKeyHex();
        if (!g_mdns->Start(mdnsConfig)) {
            LOG_WARN("Failed to start mDNS advertiser in headless mode");
        }

        while (g_running) Sleep(200);
        delete g_mdns;
        g_mdns = nullptr;
        delete g_server;
        g_server = nullptr;
        WSACleanup();
        MFShutdown();
        CoUninitialize();
        return 0;
    }

    g_localIP = localIP;

    // Load saved video settings (CLI override wins for this launch)
    LoadSettings();
    if (cmdLineDecode >= 0) {
        g_decodeMode = cmdLineDecode;
        LOG_INFO("UI: command line decode override -> %s", g_decodeMode == 1 ? "software" : "hardware");
    }
    if (cmdLineDisplay >= 0) {
        g_hiDpiMode = cmdLineDisplay;
        LOG_INFO("UI: command line display override -> %s", g_hiDpiMode == 1 ? "retina" : "native");
    }

    // Hide the console window now that interactive setup is done; logs go to winairplay.log
    if (HWND con = GetConsoleWindow()) {
        ShowWindow(con, SW_HIDE);
    }

    LoadAppIcons(hInstance);
    g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    // Create the main window
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"WinAirplay";
    wc.hIcon = g_iconLarge;
    wc.hIconSm = g_iconSmall;
    RegisterClassExW(&wc);

    RECT rect = { 0, 0, kDefaultWidth, kDefaultHeight };
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);

    g_hWnd = CreateWindowExW(
        0, L"WinAirplay", L"WinAirplay",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rect.right - rect.left, rect.bottom - rect.top,
        nullptr, nullptr, hInstance, nullptr);

    if (!g_hWnd) {
        LOG_ERROR("Failed to create window");
        return 1;
    }
    if (g_iconLarge) SendMessageW(g_hWnd, WM_SETICON, ICON_BIG, (LPARAM)g_iconLarge);
    if (g_iconSmall) SendMessageW(g_hWnd, WM_SETICON, ICON_SMALL, (LPARAM)g_iconSmall);

    // Dark title bar on Windows 10/11
    BOOL darkTitle = TRUE;
    if (FAILED(DwmSetWindowAttribute(g_hWnd, 20, &darkTitle, sizeof(darkTitle)))) {
        DwmSetWindowAttribute(g_hWnd, 19, &darkTitle, sizeof(darkTitle));
    }

    CreateTrayIcon(g_hWnd);
    g_server = new AirplayServer();
    if (!cmdLinePin.empty()) g_server->SetPairingPIN(cmdLinePin);
    if (!g_server->GetRenderer()->Initialize(g_hWnd, kDefaultWidth, kDefaultHeight)) {
        LOG_ERROR("Failed to initialize D3D11 renderer");
        delete g_server;
        return 1;
    }

    g_server->GetDecoder()->SetDecodeMode(
        g_decodeMode == 1 ? H264Decoder::DecodeMode::Software : H264Decoder::DecodeMode::Hardware);
    if (!g_server->GetDecoder()->Initialize(g_server->GetRenderer()->GetDevice())) {
        LOG_WARN("Failed to initialize H264 decoder");
    }

    // Apply saved/CLI display geometry before showing the window.
    ApplyDisplayMode(g_hiDpiMode, false);

    ShowWindow(g_hWnd, nCmdShow ? nCmdShow : SW_SHOW);
    UpdateWindow(g_hWnd);
    InvalidateRect(g_hWnd, nullptr, FALSE);

    g_server->SetVideoCallback([](const uint8_t* data, size_t len, int w, int h, int64_t ts) {
        (void)data; (void)len; (void)w; (void)h; (void)ts;
    });

    if (!g_server->Start(7000, localIP)) {
        LOG_ERROR("Failed to start RTSP server on port 7000");
        delete g_server;
        return 1;
    }

    g_mdns = new MDNSAdvertiser();
    MDNSConfig mdnsConfig;
    mdnsConfig.deviceName = "WinAirplay";
    mdnsConfig.macAddress = kAirPlayAccessoryMac;
    mdnsConfig.localIP = localIP;
    mdnsConfig.airplayPort = 7000;
    mdnsConfig.raopPort = 7001;
    mdnsConfig.publicKeyHex = g_server->GetHAPPublicKeyHex();

    if (!mdnsConfig.publicKeyHex.empty()) {
        LOG_INFO("HAP public key for mDNS: %s", mdnsConfig.publicKeyHex.c_str());
    } else {
        LOG_WARN("HAP public key not available, using fallback");
    }

    if (!g_mdns->Start(mdnsConfig)) {
        LOG_WARN("Failed to start mDNS advertiser - devices may not auto-discover");
    }

    LOG_INFO("Ready! Open Screen Mirroring on your Mac/iPhone and select 'WinAirplay'");

    MSG msg;
    ULONGLONG nextResPoll = 0;
    ULONGLONG nextLogFlush = 0;
    ULONGLONG nextPerfLog = 0;
    while (g_running) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                g_running = false;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!g_running) break;

        // Auto resolution: follow the sender's stream size and refit the window.
        ULONGLONG now = GetTickCount64();
        if (now >= nextLogFlush) {
            nextLogFlush = now + 250;
            FlushLogFile();
        }
        if (g_server && now >= nextPerfLog) {
            nextPerfLog = now + 2000;
            g_server->LogPerformance();
        }
        if (g_server && g_hWnd) {
            bool videoNow = g_server->GetRenderer()->HasVideo();
            if (videoNow != g_lastVideoActive) {
                g_lastVideoActive = videoNow;
                if (!videoNow) ReturnToWelcomeScreen();
            }
        }
        if (now >= nextResPoll) {
            nextResPoll = now + 150;
            if (g_server && !g_fullscreen) {
                H264Decoder* dec = g_server->GetDecoder();
                int sw = dec->GetSourceWidth();
                int sh = dec->GetSourceHeight();
                if (sw > 0 && sh > 0 && (sw != g_lastAutoW || sh != g_lastAutoH)) {
                    g_lastAutoW = sw;
                    g_lastAutoH = sh;
                    ResizeMainWindowToClient(sw, sh);
                }
            }
        }
        Sleep(10);
    }

    LOG_INFO("Shutting down...");
    FlushLogFile();
    if (g_settingsHwnd && IsWindow(g_settingsHwnd)) DestroyWindow(g_settingsHwnd);
    if (g_mdns) {
        delete g_mdns;
        g_mdns = nullptr;
    }
    if (g_server) {
        delete g_server;
        g_server = nullptr;
    }
    RemoveTrayIcon(g_hWnd);
    if (g_hWnd && IsWindow(g_hWnd)) DestroyWindow(g_hWnd);
    g_hWnd = nullptr;
    if (g_iconSmall && g_iconSmall != g_iconLarge) DestroyIcon(g_iconSmall);
    if (g_iconLarge) DestroyIcon(g_iconLarge);
    g_iconSmall = g_iconLarge = nullptr;

    WSACleanup();
    MFShutdown();
    CoUninitialize();
    return 0;
}

// ---------- System tray icon ----------
static NOTIFYICONDATAW g_nid = {};

void CreateTrayIcon(HWND hwnd) {
    memset(&g_nid, 0, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = g_iconSmall ? g_iconSmall : LoadIcon(nullptr, IDI_APPLICATION);
    wcscpy_s(g_nid.szTip, L"WinAirplay");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
}

void RemoveTrayIcon(HWND hwnd) {
    (void)hwnd;
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
}
