/*
 * mc_ha_tray.c - Lightweight pure C17 Windows system tray companion for MCHAAgent.
 *
 * Displays live status of the MCHAAgent Windows Service and Plex Media Server
 * in the Windows notification area without requiring the secret auth token.
 *
 * Build with MSVC (x64):
 *   cl /nologo /TC /std:c17 /MT /O2 /W4 /WX /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN ^
 *      mc_ha_tray.c /Fe:mc-ha-tray.exe ^
 *      /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib shell32.lib advapi32.lib
 */

#define _CRT_SECURE_NO_WARNINGS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define SERVICE_NAME        L"MCHAAgent"
#define MUTEX_NAME          L"Local\\MCHA_Tray_SingleInstance"
#define WND_CLASS_NAME      L"MCHATrayHiddenWindow"
#define DATA_DIR_W          L"C:\\ProgramData\\MC-HA-Agent"
#define LOG_PATH_W          L"C:\\ProgramData\\MC-HA-Agent\\agent.log"
#define PLEX_EXE_W          L"C:\\Program Files\\Plex\\Plex Media Server\\Plex Media Server.exe"
#define HA_URL_W            L"http://homeassistant.local:8123"

#define WM_TRAYICON         (WM_APP + 1)
#define TIMER_REFRESH_ID    1
#define REFRESH_INTERVAL_MS 10000

#define IDM_STATUS_SVC      1001
#define IDM_STATUS_METRICS  1002
#define IDM_OPEN_HA         1003
#define IDM_OPEN_LOG        1004
#define IDM_OPEN_DATA       1005
#define IDM_RESTART_SVC     1006
#define IDM_RESTART_PLEX    1007
#define IDM_EXIT            1008

typedef enum {
    STATE_OK = 0,       /* Service running + Plex running */
    STATE_WARN = 1,     /* Service running + Plex stopped */
    STATE_ERR = 2       /* Service stopped / error */
} TrayState;

typedef struct {
    bool     svc_running;
    bool     plex_running;
    double   cpu_percent;
    double   mem_percent;
    uint64_t uptime_hours;
} StatusSnapshot;

static HWND            g_hwnd             = NULL;
static NOTIFYICONDATAW g_nid;
static bool            g_tray_added       = false;
static UINT            g_msg_taskbar      = 0;
static HICON           g_icon_ok          = NULL;
static HICON           g_icon_warn        = NULL;
static HICON           g_icon_err         = NULL;
static TrayState       g_current_state    = STATE_ERR;
static StatusSnapshot  g_status;

static bool            g_cpu_init         = false;
static uint64_t        g_prev_idle        = 0;
static uint64_t        g_prev_kernel      = 0;
static uint64_t        g_prev_user        = 0;

/* --------------------------------------------------------------------------
 * Procedural crisp 32x32 ARGB status icon generator
 * Draws a Home Assistant blue house silhouette with a colored status dot.
 * -------------------------------------------------------------------------- */

static void blend_pixel(uint32_t *px, int w, int h, int x, int y,
                        uint8_t r, uint8_t g, uint8_t b, double alpha) {
    if (x < 0 || y < 0 || x >= w || y >= h || alpha <= 0.0) {
        return;
    }
    if (alpha > 1.0) {
        alpha = 1.0;
    }
    uint32_t dst = px[y * w + x];
    double da = (double)((dst >> 24) & 0xFF) / 255.0;
    double dr = (double)((dst >> 16) & 0xFF);
    double dg = (double)((dst >> 8) & 0xFF);
    double db = (double)(dst & 0xFF);

    double out_a = alpha + da * (1.0 - alpha);
    if (out_a <= 1e-6) {
        px[y * w + x] = 0;
        return;
    }
    double out_r = (r * alpha + dr * da * (1.0 - alpha)) / out_a;
    double out_g = (g * alpha + dg * da * (1.0 - alpha)) / out_a;
    double out_b = (b * alpha + db * da * (1.0 - alpha)) / out_a;

    uint32_t a8 = (uint32_t)(out_a * 255.0 + 0.5);
    uint32_t r8 = (uint32_t)(out_r + 0.5);
    uint32_t g8 = (uint32_t)(out_g + 0.5);
    uint32_t b8 = (uint32_t)(out_b + 0.5);
    if (a8 > 255) a8 = 255;
    if (r8 > 255) r8 = 255;
    if (g8 > 255) g8 = 255;
    if (b8 > 255) b8 = 255;

    px[y * w + x] = (a8 << 24) | (r8 << 16) | (g8 << 8) | b8;
}

static double clamp01(double v) {
    if (v < 0.0) return 0.0;
    if (v > 1.0) return 1.0;
    return v;
}

static HICON create_status_icon(uint8_t dot_r, uint8_t dot_g, uint8_t dot_b) {
    const int size = 32;
    BITMAPV5HEADER bi;
    memset(&bi, 0, sizeof(bi));
    bi.bV5Size        = sizeof(bi);
    bi.bV5Width       = size;
    bi.bV5Height      = -size; /* top-down */
    bi.bV5Planes      = 1;
    bi.bV5BitCount    = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask     = 0x00FF0000;
    bi.bV5GreenMask   = 0x0000FF00;
    bi.bV5BlueMask    = 0x000000FF;
    bi.bV5AlphaMask   = 0xFF000000;

    void *bits = NULL;
    HDC hdc = GetDC(NULL);
    HBITMAP color_bmp = CreateDIBSection(hdc, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
    ReleaseDC(NULL, hdc);
    if (!color_bmp || !bits) {
        if (color_bmp) DeleteObject(color_bmp);
        return NULL;
    }

    uint32_t *px = (uint32_t *)bits;
    memset(px, 0, (size_t)(size * size) * sizeof(uint32_t));

    /* Rounded blue badge background (#18BCF2) */
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            double fx = (double)x + 0.5;
            double fy = (double)y + 0.5;

            /* Rounded square centered at (15, 15), half-size 12, radius 5 */
            double qx = fabs(fx - 15.0) - 7.5;
            double qy = fabs(fy - 15.0) - 7.5;
            double ox = qx > 0.0 ? qx : 0.0;
            double oy = qy > 0.0 ? qy : 0.0;
            double inside = (qx > qy ? qx : qy);
            if (inside > 0.0) inside = 0.0;
            double sdf = sqrt(ox * ox + oy * oy) + inside - 5.0;
            double a_bg = clamp01(0.5 - sdf);
            if (a_bg > 0.0) {
                blend_pixel(px, size, size, x, y, 24, 188, 242, a_bg);
            }

            /* Crisp white house icon inside badge */
            bool in_roof = (fy >= 7.5 && fy <= 15.0 && fabs(fx - 15.0) <= (fy - 7.0) * 1.12);
            bool in_body = (fx >= 10.0 && fx <= 20.0 && fy >= 14.5 && fy <= 22.0);
            bool in_door = (fx >= 13.5 && fx <= 16.5 && fy >= 17.5 && fy <= 22.0);
            if ((in_roof || in_body) && !in_door) {
                blend_pixel(px, size, size, x, y, 255, 255, 255, 0.96);
            }

            /* Status dot in bottom-right corner with dark ring for contrast */
            double dx = fx - 24.5;
            double dy = fy - 24.5;
            double dist = sqrt(dx * dx + dy * dy);
            double a_ring = clamp01(6.8 - dist);
            if (a_ring > 0.0) {
                blend_pixel(px, size, size, x, y, 20, 24, 30, a_ring);
            }
            double a_dot = clamp01(5.1 - dist);
            if (a_dot > 0.0) {
                blend_pixel(px, size, size, x, y, dot_r, dot_g, dot_b, a_dot);
            }
        }
    }

    HBITMAP mask_bmp = CreateBitmap(size, size, 1, 1, NULL);
    ICONINFO ii;
    memset(&ii, 0, sizeof(ii));
    ii.fIcon    = TRUE;
    ii.hbmColor = color_bmp;
    ii.hbmMask  = mask_bmp;

    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(color_bmp);
    DeleteObject(mask_bmp);
    return icon;
}

/* --------------------------------------------------------------------------
 * Status probing (no elevated rights or secrets needed)
 * -------------------------------------------------------------------------- */

static uint64_t ft_to_u64(FILETIME ft) {
    return ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
}

static double sample_cpu(void) {
    FILETIME fi, fk, fu;
    if (!GetSystemTimes(&fi, &fk, &fu)) {
        return g_status.cpu_percent;
    }
    uint64_t idle   = ft_to_u64(fi);
    uint64_t kernel = ft_to_u64(fk);
    uint64_t user   = ft_to_u64(fu);

    double pct = g_status.cpu_percent;
    if (g_cpu_init) {
        uint64_t di = idle   - g_prev_idle;
        uint64_t dk = kernel - g_prev_kernel;
        uint64_t du = user   - g_prev_user;
        uint64_t total = dk + du;
        if (total > 0) {
            uint64_t busy = (total > di) ? (total - di) : 0;
            pct = (100.0 * (double)busy) / (double)total;
            if (pct < 0.0) pct = 0.0;
            if (pct > 100.0) pct = 100.0;
        }
    } else {
        g_cpu_init = true;
        pct = 0.0;
    }

    g_prev_idle   = idle;
    g_prev_kernel = kernel;
    g_prev_user   = user;
    return pct;
}

static bool is_service_running(void) {
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) {
        return false;
    }
    SC_HANDLE svc = OpenServiceW(scm, SERVICE_NAME, SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return false;
    }
    SERVICE_STATUS ss;
    bool running = (QueryServiceStatus(svc, &ss) && ss.dwCurrentState == SERVICE_RUNNING);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return running;
}

static bool is_process_running_w(const wchar_t *exe_name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exe_name) == 0) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

static void terminate_processes_by_name(const wchar_t *exe_name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return;
    }
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exe_name) == 0) {
                HANDLE hp = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
                if (hp) {
                    if (TerminateProcess(hp, 0)) {
                        WaitForSingleObject(hp, 5000);
                    }
                    CloseHandle(hp);
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
}

static HICON icon_for_state(TrayState st) {
    if (st == STATE_OK && g_icon_ok)     return g_icon_ok;
    if (st == STATE_WARN && g_icon_warn) return g_icon_warn;
    if (g_icon_err)                      return g_icon_err;
    return LoadIconW(NULL, IDI_APPLICATION);
}

static void refresh_status(void) {
    g_status.svc_running  = is_service_running();
    g_status.plex_running = is_process_running_w(L"Plex Media Server.exe");
    g_status.cpu_percent  = sample_cpu();
    g_status.uptime_hours = GetTickCount64() / (1000ULL * 3600ULL);

    MEMORYSTATUSEX ms;
    memset(&ms, 0, sizeof(ms));
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0) {
        uint64_t used = ms.ullTotalPhys - ms.ullAvailPhys;
        g_status.mem_percent = (100.0 * (double)used) / (double)ms.ullTotalPhys;
    }

    if (!g_status.svc_running) {
        g_current_state = STATE_ERR;
    } else if (!g_status.plex_running) {
        g_current_state = STATE_WARN;
    } else {
        g_current_state = STATE_OK;
    }

    if (g_tray_added) {
        g_nid.uFlags = NIF_ICON | NIF_TIP;
        g_nid.hIcon  = icon_for_state(g_current_state);
        _snwprintf(
            g_nid.szTip, sizeof(g_nid.szTip) / sizeof(wchar_t),
            L"MC HA Agent (%s)\nPlex: %s | CPU: %.0f%% | RAM: %.0f%%",
            g_status.svc_running ? L"Running" : L"Stopped",
            g_status.plex_running ? L"Running" : L"Stopped",
            g_status.cpu_percent,
            g_status.mem_percent
        );
        g_nid.szTip[(sizeof(g_nid.szTip) / sizeof(wchar_t)) - 1] = L'\0';
        Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    }
}

static void add_tray_icon(HWND hwnd) {
    memset(&g_nid, 0, sizeof(g_nid));
    g_nid.cbSize           = sizeof(g_nid);
    g_nid.hWnd             = hwnd;
    g_nid.uID              = 1;
    g_nid.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon            = icon_for_state(g_current_state);
    wcsncpy(g_nid.szTip, L"MC HA Agent", (sizeof(g_nid.szTip) / sizeof(wchar_t)) - 1);

    if (Shell_NotifyIconW(NIM_ADD, &g_nid)) {
        g_tray_added = true;
        refresh_status();
    }
}

static void remove_tray_icon(void) {
    if (g_tray_added) {
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        g_tray_added = false;
    }
}

/* --------------------------------------------------------------------------
 * Menu actions
 * -------------------------------------------------------------------------- */

static void restart_agent_service(void) {
    ShellExecuteW(
        g_hwnd,
        L"runas",
        L"cmd.exe",
        L"/c net stop MCHAAgent & net start MCHAAgent",
        NULL,
        SW_HIDE
    );
}

static void restart_plex_local(void) {
    terminate_processes_by_name(L"Plex Media Server.exe");
    terminate_processes_by_name(L"Plex Tuner Service.exe");
    Sleep(1500);
    ShellExecuteW(g_hwnd, L"open", PLEX_EXE_W, NULL, NULL, SW_SHOWNORMAL);
    Sleep(1000);
    refresh_status();
}

static void show_context_menu(HWND hwnd) {
    refresh_status();

    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return;
    }

    wchar_t line1[128];
    _snwprintf(line1, sizeof(line1) / sizeof(wchar_t),
               L"MC HA Agent: %s  (Plex: %s)",
               g_status.svc_running ? L"Running" : L"Stopped",
               g_status.plex_running ? L"Running" : L"Stopped");
    line1[127] = L'\0';

    wchar_t line2[128];
    _snwprintf(line2, sizeof(line2) / sizeof(wchar_t),
               L"CPU: %.1f%%  |  RAM: %.1f%%  |  Uptime: %lluh",
               g_status.cpu_percent,
               g_status.mem_percent,
               (unsigned long long)g_status.uptime_hours);
    line2[127] = L'\0';

    AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, IDM_STATUS_SVC, line1);
    AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, IDM_STATUS_METRICS, line2);
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_OPEN_HA, L"Open Home Assistant");
    AppendMenuW(menu, MF_STRING, IDM_OPEN_LOG, L"View Agent Log");
    AppendMenuW(menu, MF_STRING, IDM_OPEN_DATA, L"Open Data Folder");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_RESTART_SVC, L"Restart Agent Service");
    AppendMenuW(menu, MF_STRING, IDM_RESTART_PLEX, L"Restart Plex Media Server");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Exit Tray Icon");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    UINT cmd = (UINT)TrackPopupMenu(
        menu,
        TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
        pt.x, pt.y,
        0, hwnd, NULL
    );
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);

    switch (cmd) {
        case IDM_OPEN_HA:
            ShellExecuteW(hwnd, L"open", HA_URL_W, NULL, NULL, SW_SHOWNORMAL);
            break;
        case IDM_OPEN_LOG:
            ShellExecuteW(hwnd, L"open", L"notepad.exe", LOG_PATH_W, NULL, SW_SHOWNORMAL);
            break;
        case IDM_OPEN_DATA:
            ShellExecuteW(hwnd, L"explore", DATA_DIR_W, NULL, NULL, SW_SHOWNORMAL);
            break;
        case IDM_RESTART_SVC:
            restart_agent_service();
            break;
        case IDM_RESTART_PLEX:
            restart_plex_local();
            break;
        case IDM_EXIT:
            DestroyWindow(hwnd);
            break;
        default:
            break;
    }
}

/* --------------------------------------------------------------------------
 * Window procedure & entry point
 * -------------------------------------------------------------------------- */

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_msg_taskbar != 0 && msg == g_msg_taskbar) {
        g_tray_added = false;
        add_tray_icon(hwnd);
        return 0;
    }

    switch (msg) {
        case WM_CREATE:
            g_msg_taskbar = RegisterWindowMessageW(L"TaskbarCreated");
            refresh_status();
            add_tray_icon(hwnd);
            SetTimer(hwnd, TIMER_REFRESH_ID, REFRESH_INTERVAL_MS, NULL);
            return 0;

        case WM_TIMER:
            if (wParam == TIMER_REFRESH_ID) {
                refresh_status();
            }
            return 0;

        case WM_TRAYICON:
            if (lParam == WM_RBUTTONUP || lParam == WM_LBUTTONUP || lParam == WM_CONTEXTMENU) {
                show_context_menu(hwnd);
            }
            return 0;

        case WM_ENDSESSION:
            remove_tray_icon();
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, TIMER_REFRESH_ID);
            remove_tray_icon();
            PostQuitMessage(0);
            return 0;

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR lpCmdLine, int nCmdShow) {
    (void)hPrev;
    (void)lpCmdLine;
    (void)nCmdShow;

    HANDLE mutex = CreateMutexW(NULL, TRUE, MUTEX_NAME);
    if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mutex) CloseHandle(mutex);
        return 0;
    }

    g_icon_ok   = create_status_icon(46, 204, 113);  /* Green */
    g_icon_warn = create_status_icon(241, 196, 15);  /* Amber */
    g_icon_err  = create_status_icon(231, 76, 60);   /* Red */

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = wnd_proc;
    wc.hInstance     = hInst;
    wc.lpszClassName = WND_CLASS_NAME;

    if (!RegisterClassExW(&wc)) {
        CloseHandle(mutex);
        return 1;
    }

    g_hwnd = CreateWindowExW(
        0,
        WND_CLASS_NAME,
        L"MC HA Agent Tray",
        0,
        0, 0, 0, 0,
        NULL,
        NULL,
        hInst,
        NULL
    );
    if (!g_hwnd) {
        CloseHandle(mutex);
        return 1;
    }

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_icon_ok)   DestroyIcon(g_icon_ok);
    if (g_icon_warn) DestroyIcon(g_icon_warn);
    if (g_icon_err)  DestroyIcon(g_icon_err);
    CloseHandle(mutex);
    return 0;
}
