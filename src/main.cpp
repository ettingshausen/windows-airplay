// main.cpp - WinAirplay: AirPlay Receiver for Windows 11
// Entry point, window management, and application lifecycle

#include "utils.h"
#include "airplay_server.h"
#include "mdns_advertiser.h"
#include <shellapi.h>
#include <shellscalingapi.h>
#pragma comment(lib, "shcore.lib")

// Application state
static AirplayServer* g_server = nullptr;
static MDNSAdvertiser* g_mdns = nullptr;
static HINSTANCE g_hInstance = nullptr;
static HWND g_hWnd = nullptr;
static bool g_running = true;
static bool g_fullscreen = false;

// Window dimensions
static const int kDefaultWidth = 1280;
static const int kDefaultHeight = 720;

// Forward declarations
LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
void CreateTrayIcon(HWND hwnd);
void RemoveTrayIcon(HWND hwnd);

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                    PWSTR pCmdLine, int nCmdShow) {
    g_hInstance = hInstance;

    // Enable DPI awareness
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // Initialize COM
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    // Initialize Winsock
    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);

    // Get system info
    std::string localIP = GetLocalIPAddress();
    std::string macAddr = GetMacAddress();

    LOG_INFO("============================================");
    LOG_INFO("  WinAirplay - AirPlay Receiver for Windows");
    LOG_INFO("============================================");
    LOG_INFO("Local IP: %s", localIP.c_str());
    LOG_INFO("MAC Address: %s", macAddr.c_str());

    // Create the main window
    WNDCLASSEX wc = {};
    wc.cbSize = sizeof(WNDCLASSEX);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"WinAirplay";
    wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    wc.hIconSm = LoadIcon(nullptr, IDI_APPLICATION);
    RegisterClassEx(&wc);

    RECT rect = {0, 0, kDefaultWidth, kDefaultHeight};
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);

    g_hWnd = CreateWindowEx(
        0, L"WinAirplay", L"WinAirplay - AirPlay Receiver",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rect.right - rect.left, rect.bottom - rect.top,
        nullptr, nullptr, hInstance, nullptr);

    if (!g_hWnd) {
        LOG_ERROR("Failed to create window");
        return 1;
    }

    ShowWindow(g_hWnd, nCmdShow);
    UpdateWindow(g_hWnd);

    // Create system tray icon
    CreateTrayIcon(g_hWnd);

    // Initialize the renderer
    g_server = new AirplayServer();
    if (!g_server->GetRenderer()->Initialize(g_hWnd, kDefaultWidth, kDefaultHeight)) {
        LOG_ERROR("Failed to initialize D3D11 renderer");
        delete g_server;
        return 1;
    }

    // Initialize the H.264 decoder
    if (!g_server->GetDecoder()->Initialize(g_server->GetRenderer()->GetDevice())) {
        LOG_WARN("Failed to initialize H264 decoder");
    }

    // Set up video callback
    g_server->SetVideoCallback([](const uint8_t* data, size_t len, int w, int h, int64_t ts) {
        // Frame data is forwarded to the renderer in ProcessVideoStream
    });

    // Start the RTSP server
    if (!g_server->Start(7000)) {
        LOG_ERROR("Failed to start RTSP server on port 7000");
        delete g_server;
        return 1;
    }

    // Start mDNS advertisement
    g_mdns = new MDNSAdvertiser();
    MDNSConfig mdnsConfig;
    mdnsConfig.deviceName = "WinAirplay";
    mdnsConfig.macAddress = macAddr;
    mdnsConfig.localIP = localIP;
    mdnsConfig.airplayPort = 7000;
    mdnsConfig.raopPort = 7001;

    if (!g_mdns->Start(mdnsConfig)) {
        LOG_WARN("Failed to start mDNS advertiser - devices may not auto-discover");
    }

    LOG_INFO("Ready! Open AirPlay on your Mac/iPhone and select 'WinAirplay'");

    // Main message loop
    MSG msg;
    while (g_running) {
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                g_running = false;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }

        // Sleep to avoid burning CPU
        Sleep(10);
    }

    // Cleanup
    LOG_INFO("Shutting down...");

    delete g_mdns;
    g_mdns = nullptr;

    delete g_server;
    g_server = nullptr;

    RemoveTrayIcon(g_hWnd);
    DestroyWindow(g_hWnd);

    WSACleanup();
    CoUninitialize();

    return 0;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CLOSE:
        if (g_fullscreen) {
            // Exit fullscreen first
            if (g_server) g_server->GetRenderer()->ToggleFullscreen();
            g_fullscreen = false;
        } else {
            // Minimize to tray instead of closing
            ShowWindow(hwnd, SW_HIDE);
        }
        return 0;

    case WM_DESTROY:
        g_running = false;
        PostQuitMessage(0);
        return 0;

    case WM_SIZE:
        if (g_server && wParam != SIZE_MINIMIZED) {
            int width = LOWORD(lParam);
            int height = HIWORD(lParam);
            g_server->GetRenderer()->Resize(width, height);
        }
        return 0;

    case WM_KEYDOWN:
        switch (wParam) {
        case VK_ESCAPE:
            if (g_fullscreen) {
                if (g_server) g_server->GetRenderer()->ToggleFullscreen();
                g_fullscreen = false;
                SetWindowLong(hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW);
                SetWindowPos(hwnd, HWND_TOP, 100, 100, kDefaultWidth, kDefaultHeight,
                    SWP_FRAMECHANGED);
            } else {
                ShowWindow(hwnd, SW_HIDE); // Minimize to tray
            }
            break;
        case VK_F11:
        case VK_RETURN: // Alt+Enter handled elsewhere
            if (g_server) {
                g_server->GetRenderer()->ToggleFullscreen();
                g_fullscreen = !g_fullscreen;
                if (g_fullscreen) {
                    SetWindowLong(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
                    SetWindowPos(hwnd, HWND_TOP, 0, 0,
                        GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
                        SWP_FRAMECHANGED);
                } else {
                    SetWindowLong(hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW);
                    SetWindowPos(hwnd, HWND_TOP, 100, 100, kDefaultWidth, kDefaultHeight,
                        SWP_FRAMECHANGED);
                }
            }
            break;
        }
        return 0;

    case WM_SYSCOMMAND:
        // Handle system tray messages
        if (wParam == SC_RESTORE) {
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
        }
        break;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        // Fill with black
        RECT rect;
        GetClientRect(hwnd, &rect);
        FillRect(hdc, &rect, (HBRUSH)GetStockObject(BLACK_BRUSH));

        // Draw text
        SetTextColor(hdc, RGB(200, 200, 200));
        SetBkMode(hdc, TRANSPARENT);

        // Title
        HFONT hFont = CreateFont(28, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                                  0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HFONT hOldFont = (HFONT)SelectObject(hdc, hFont);
        RECT titleRect = {30, 30, 800, 70};
        DrawText(hdc, L"WinAirplay", -1, &titleRect, DT_LEFT | DT_TOP);

        // Status
        HFONT hFont2 = CreateFont(18, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                   0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        SelectObject(hdc, hFont2);
        DeleteObject(hFont2);

        SetTextColor(hdc, RGB(150, 200, 150));
        RECT statusRect = {30, 80, 800, 110};
        DrawText(hdc, L"Waiting for AirPlay connection...", -1, &statusRect, DT_LEFT | DT_TOP);

        SetTextColor(hdc, RGB(180, 180, 180));
        RECT ipRect = {30, 120, 800, 150};
        std::wstring ipText = L"IP: 192.168.25.54  |  Port: 7000  |  F11 = Fullscreen  |  ESC = Minimize";
        DrawText(hdc, ipText.c_str(), -1, &ipRect, DT_LEFT | DT_TOP);

        SetTextColor(hdc, RGB(120, 120, 120));
        RECT helpRect = {30, 160, 800, 190};
        DrawText(hdc, L"On your Mac: System Settings > Displays > AirPlay > Select WinAirplay", -1, &helpRect, DT_LEFT | DT_TOP);

        SelectObject(hdc, hOldFont);
        DeleteObject(hFont);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1; // Prevent flicker

    default:
        return DefWindowProc(hwnd, msg, wParam, lParam);
    }
    return 0;
}

// System tray icon
#define WM_TRAYICON (WM_USER + 100)
#define ID_TRAY_SHOW 2001
#define ID_TRAY_EXIT 2002

static NOTIFYICONDATAA g_nid = {};

void CreateTrayIcon(HWND hwnd) {
    memset(&g_nid, 0, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    strncpy(g_nid.szTip, "WinAirplay", sizeof(g_nid.szTip));
    Shell_NotifyIconA(NIM_ADD, &g_nid);
}

void RemoveTrayIcon(HWND hwnd) {
    Shell_NotifyIconA(NIM_DELETE, &g_nid);
}
