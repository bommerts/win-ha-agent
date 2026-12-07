/*
 * mc_ha_setup.c - Pure C17 one-click Windows GUI installer and uninstaller
 * for MC Home Assistant Agent (win-ha-agent).
 *
 * Embeds mc-ha-agent.exe and mc-ha-tray.exe as RCDATA resources so users only
 * download and double-click a single executable.
 */

#define _CRT_SECURE_NO_WARNINGS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <commctrl.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <wtsapi32.h>

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define APP_VERSION         L"1.1.0"
#define SERVICE_NAME        L"MCHAAgent"
#define INSTALL_DIR_W       L"C:\\Program Files\\MC-HA-Agent"
#define AGENT_DST_W         L"C:\\Program Files\\MC-HA-Agent\\mc-ha-agent.exe"
#define TRAY_DST_W          L"C:\\Program Files\\MC-HA-Agent\\mc-ha-tray.exe"
#define SETUP_DST_W         L"C:\\Program Files\\MC-HA-Agent\\win-ha-agent-setup.exe"
#define DATA_DIR_W          L"C:\\ProgramData\\MC-HA-Agent"
#define CONFIG_PATH_W       L"C:\\ProgramData\\MC-HA-Agent\\config.ini"
#define DEFAULT_PLEX_EXE_W  L"C:\\Program Files\\Plex\\Plex Media Server\\Plex Media Server.exe"
#define UNINSTALL_REG_W     L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\MCHAAgent"
#define RUN_REG_W           L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run"
#define RUN_VAL_W           L"MC-HA-Tray"
#define FW_RULE_NAME_W      L"MC Home Assistant Agent"
#define WND_CLASS_W         L"MCHASetupMainWindow"

#define IDR_AGENT_EXE       101
#define IDR_TRAY_EXE        102

#define IDC_EDIT_HA_IP      201
#define IDC_EDIT_PORT       202
#define IDC_EDIT_PLEX_USER  203
#define IDC_EDIT_PLEX_EXE   204
#define IDC_CHK_TRAY        205
#define IDC_BTN_INSTALL     206
#define IDC_BTN_UNINSTALL   207
#define IDC_BTN_CLOSE       208
#define IDC_EDIT_OUTPUT     209
#define IDC_BTN_COPY_CMD    210
#define IDC_BTN_COPY_TOKEN  211
#define IDC_LBL_STATUS      212

static HWND   g_hwnd           = NULL;
static HFONT  g_font_ui        = NULL;
static HFONT  g_font_title     = NULL;
static HFONT  g_font_mono      = NULL;
static HWND   g_ed_ha_ip       = NULL;
static HWND   g_ed_port        = NULL;
static HWND   g_ed_plex_user   = NULL;
static HWND   g_ed_plex_exe    = NULL;
static HWND   g_chk_tray       = NULL;
static HWND   g_btn_install    = NULL;
static HWND   g_btn_uninstall  = NULL;
static HWND   g_btn_copy_cmd   = NULL;
static HWND   g_btn_copy_tok   = NULL;
static HWND   g_lbl_status     = NULL;
static HWND   g_ed_output      = NULL;

static wchar_t g_last_token[128]   = L"";
static wchar_t g_last_ha_cmd[1024] = L"";
static int     g_dpi               = 96;

static int scale_px(int px) {
    return MulDiv(px, g_dpi, 96);
}

/* --------------------------------------------------------------------------
 * Small string, file, and process utilities
 * -------------------------------------------------------------------------- */

static void trim_ascii(char *s) {
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
}

static bool wide_to_utf8(const wchar_t *src, char *dst, size_t dst_size) {
    if (dst_size == 0) return false;
    int r = WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, (int)dst_size, NULL, NULL);
    if (r <= 0) {
        dst[0] = '\0';
        return false;
    }
    return true;
}

static void utf8_to_wide(const char *src, wchar_t *dst, size_t dst_count) {
    if (dst_count == 0) return;
    int r = MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, (int)dst_count);
    if (r <= 0) dst[0] = L'\0';
    else dst[dst_count - 1] = L'\0';
}

static void copy_to_clipboard(HWND hwnd, const wchar_t *text) {
    if (!text || text[0] == L'\0') return;
    size_t bytes = (wcslen(text) + 1) * sizeof(wchar_t);
    HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hmem) return;
    void *ptr = GlobalLock(hmem);
    if (ptr) {
        memcpy(ptr, text, bytes);
        GlobalUnlock(hmem);
    }
    if (OpenClipboard(hwnd)) {
        EmptyClipboard();
        SetClipboardData(CF_UNICODETEXT, hmem);
        CloseClipboard();
    } else {
        GlobalFree(hmem);
    }
}

static bool run_hidden_cmd(const wchar_t *exe, wchar_t *cmdline, DWORD *out_exit) {
    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));

    if (!CreateProcessW(exe, cmdline, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        if (out_exit) *out_exit = GetLastError();
        return false;
    }
    WaitForSingleObject(pi.hProcess, 20000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (out_exit) *out_exit = code;
    return true;
}

static void terminate_processes_by_name(const wchar_t *exe_name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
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

static bool extract_resource_to_file(WORD res_id, const wchar_t *dest_path) {
    HRSRC hr = FindResourceW(NULL, MAKEINTRESOURCEW(res_id), RT_RCDATA);
    if (!hr) return false;
    DWORD size = SizeofResource(NULL, hr);
    HGLOBAL hg = LoadResource(NULL, hr);
    if (!hg || size == 0) return false;
    const void *data = LockResource(hg);
    if (!data) return false;

    HANDLE hf = CreateFileW(dest_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(hf, data, size, &written, NULL);
    CloseHandle(hf);
    return (ok && written == size);
}

static bool generate_hex_token(char *out_hex, size_t out_size) {
    if (out_size < 65) return false;
    unsigned char raw[32];
    if (BCryptGenRandom(NULL, raw, (ULONG)sizeof(raw), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        return false;
    }
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out_hex[i * 2]     = hex[(raw[i] >> 4) & 0xF];
        out_hex[i * 2 + 1] = hex[raw[i] & 0xF];
    }
    out_hex[64] = '\0';
    return true;
}

static bool is_installed_now(void) {
    if (GetFileAttributesW(AGENT_DST_W) != INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, SERVICE_NAME, SERVICE_QUERY_STATUS);
    bool exists = (svc != NULL);
    if (svc) CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return exists;
}

static bool stop_agent_service(void) {
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, SERVICE_NAME, SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return true; /* Not installed */
    }
    SERVICE_STATUS ss;
    if (QueryServiceStatus(svc, &ss) && ss.dwCurrentState != SERVICE_STOPPED) {
        ControlService(svc, SERVICE_CONTROL_STOP, &ss);
        for (int i = 0; i < 30; i++) {
            Sleep(250);
            if (!QueryServiceStatus(svc, &ss) || ss.dwCurrentState == SERVICE_STOPPED) {
                break;
            }
        }
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return true;
}

static bool start_agent_service(void) {
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, SERVICE_NAME, SERVICE_START | SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return false;
    }
    BOOL ok = StartServiceW(svc, 0, NULL);
    if (!ok && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) {
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        return false;
    }
    SERVICE_STATUS ss;
    bool running = false;
    for (int i = 0; i < 24; i++) {
        Sleep(250);
        if (QueryServiceStatus(svc, &ss) && ss.dwCurrentState == SERVICE_RUNNING) {
            running = true;
            break;
        }
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return running;
}

/* --------------------------------------------------------------------------
 * Auto-detection helpers (existing config, homeassistant.local, local IP)
 * -------------------------------------------------------------------------- */

static bool resolve_ha_ip(wchar_t *out_ip, size_t out_count) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    bool ok = false;
    if (getaddrinfo("homeassistant.local", NULL, &hints, &res) == 0 && res) {
        struct sockaddr_in *sin = (struct sockaddr_in *)res->ai_addr;
        char ip[64] = {0};
        if (inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip))) {
            utf8_to_wide(ip, out_ip, out_count);
            ok = true;
        }
        freeaddrinfo(res);
    }
    WSACleanup();
    return ok;
}

static void detect_local_ip_for_peer(const char *peer_ip, char *out_ip, size_t out_size) {
    snprintf(out_ip, out_size, "<THIS_WINDOWS_IP>");
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return;

    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s != INVALID_SOCKET) {
        struct sockaddr_in dst;
        memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port = htons(8123);
        if (inet_pton(AF_INET, peer_ip, &dst.sin_addr) == 1) {
            if (connect(s, (struct sockaddr *)&dst, sizeof(dst)) == 0) {
                struct sockaddr_in local;
                int len = (int)sizeof(local);
                if (getsockname(s, (struct sockaddr *)&local, &len) == 0) {
                    char tmp[64] = {0};
                    if (inet_ntop(AF_INET, &local.sin_addr, tmp, sizeof(tmp)) && strcmp(tmp, "127.0.0.1") != 0) {
                        snprintf(out_ip, out_size, "%s", tmp);
                    }
                }
            }
        }
        closesocket(s);
    }
    WSACleanup();
}

static bool verify_local_status(uint16_t port, const char *token) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        WSACleanup();
        return false;
    }

    DWORD timeout = 3000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof(timeout));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout, sizeof(timeout));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    bool ok = false;
    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        char req[512];
        int n = snprintf(req, sizeof(req),
                         "GET /status HTTP/1.1\r\n"
                         "Host: 127.0.0.1\r\n"
                         "Authorization: Bearer %s\r\n"
                         "Connection: close\r\n\r\n",
                         token);
        if (n > 0 && send(s, req, n, 0) == n) {
            char resp[512];
            int r = recv(s, resp, (int)sizeof(resp) - 1, 0);
            if (r > 0) {
                resp[r] = '\0';
                if (strstr(resp, "200 OK") != NULL) {
                    ok = true;
                }
            }
        }
    }
    closesocket(s);
    WSACleanup();
    return ok;
}

static void read_existing_config(wchar_t *ha_ip, size_t ha_sz,
                                 wchar_t *port_s, size_t port_sz,
                                 wchar_t *plex_user, size_t user_sz,
                                 wchar_t *plex_exe, size_t exe_sz,
                                 char *existing_token, size_t tok_sz) {
    if (existing_token && tok_sz > 0) existing_token[0] = '\0';
    FILE *f = _wfopen(CONFIG_PATH_W, L"rb");
    if (!f) return;

    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        trim_ascii(line);
        if (line[0] == '\0' || line[0] == '#' || line[0] == ';') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = line;
        char *v = eq + 1;
        trim_ascii(k);
        trim_ascii(v);

        if (_stricmp(k, "allowed_ip") == 0 && v[0] && ha_ip) {
            utf8_to_wide(v, ha_ip, ha_sz);
        } else if (_stricmp(k, "port") == 0 && v[0] && port_s) {
            utf8_to_wide(v, port_s, port_sz);
        } else if (_stricmp(k, "plex_user") == 0 && v[0] && plex_user) {
            utf8_to_wide(v, plex_user, user_sz);
        } else if (_stricmp(k, "plex_exe") == 0 && v[0] && plex_exe) {
            utf8_to_wide(v, plex_exe, exe_sz);
        } else if (_stricmp(k, "auth_token") == 0 && v[0] && existing_token) {
            snprintf(existing_token, tok_sz, "%s", v);
        }
    }
    fclose(f);
}

static void get_interactive_username(wchar_t *out, size_t out_count) {
    LPWSTR uname = NULL;
    DWORD bytes = 0;
    DWORD sid = WTSGetActiveConsoleSessionId();
    if (sid != 0xFFFFFFFF &&
        WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sid, WTSUserName, &uname, &bytes) &&
        uname && uname[0] != L'\0') {
        wcsncpy(out, uname, out_count - 1);
        out[out_count - 1] = L'\0';
        WTSFreeMemory(uname);
        return;
    }
    if (uname) WTSFreeMemory(uname);
    DWORD sz = (DWORD)out_count;
    if (!GetUserNameW(out, &sz)) {
        wcsncpy(out, L"admin", out_count - 1);
        out[out_count - 1] = L'\0';
    }
}

/* --------------------------------------------------------------------------
 * Core Install & Uninstall logic
 * -------------------------------------------------------------------------- */

static void set_status(const wchar_t *msg) {
    if (g_lbl_status) {
        SetWindowTextW(g_lbl_status, msg);
        UpdateWindow(g_lbl_status);
    }
}

static void register_uninstall_entry(void) {
    HKEY hk = NULL;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, UNINSTALL_REG_W, 0, NULL, 0, KEY_WRITE, NULL, &hk, NULL) != ERROR_SUCCESS) {
        return;
    }
    const wchar_t *disp = L"MC Home Assistant Agent";
    const wchar_t *pub  = L"bommerts";
    const wchar_t *url  = L"https://github.com/bommerts/win-ha-agent";
    wchar_t uninst[MAX_PATH + 32];
    _snwprintf(uninst, sizeof(uninst) / sizeof(wchar_t), L"\"%s\" --uninstall", SETUP_DST_W);
    DWORD one = 1;

    RegSetValueExW(hk, L"DisplayName", 0, REG_SZ, (const BYTE *)disp, (DWORD)((wcslen(disp) + 1) * sizeof(wchar_t)));
    RegSetValueExW(hk, L"DisplayVersion", 0, REG_SZ, (const BYTE *)APP_VERSION, (DWORD)((wcslen(APP_VERSION) + 1) * sizeof(wchar_t)));
    RegSetValueExW(hk, L"Publisher", 0, REG_SZ, (const BYTE *)pub, (DWORD)((wcslen(pub) + 1) * sizeof(wchar_t)));
    RegSetValueExW(hk, L"URLInfoAbout", 0, REG_SZ, (const BYTE *)url, (DWORD)((wcslen(url) + 1) * sizeof(wchar_t)));
    RegSetValueExW(hk, L"InstallLocation", 0, REG_SZ, (const BYTE *)INSTALL_DIR_W, (DWORD)((wcslen(INSTALL_DIR_W) + 1) * sizeof(wchar_t)));
    RegSetValueExW(hk, L"UninstallString", 0, REG_SZ, (const BYTE *)uninst, (DWORD)((wcslen(uninst) + 1) * sizeof(wchar_t)));
    RegSetValueExW(hk, L"DisplayIcon", 0, REG_SZ, (const BYTE *)TRAY_DST_W, (DWORD)((wcslen(TRAY_DST_W) + 1) * sizeof(wchar_t)));
    RegSetValueExW(hk, L"NoModify", 0, REG_DWORD, (const BYTE *)&one, sizeof(one));
    RegSetValueExW(hk, L"NoRepair", 0, REG_DWORD, (const BYTE *)&one, sizeof(one));
    RegCloseKey(hk);
}

static bool do_install(void) {
    wchar_t w_ha_ip[64]     = {0};
    wchar_t w_port[16]      = {0};
    wchar_t w_plex_user[128]= {0};
    wchar_t w_plex_exe[MAX_PATH] = {0};

    GetWindowTextW(g_ed_ha_ip, w_ha_ip, 64);
    GetWindowTextW(g_ed_port, w_port, 16);
    GetWindowTextW(g_ed_plex_user, w_plex_user, 128);
    GetWindowTextW(g_ed_plex_exe, w_plex_exe, MAX_PATH);
    bool install_tray = (SendMessageW(g_chk_tray, BM_GETCHECK, 0, 0) == BST_CHECKED);

    char ha_ip[64] = {0};
    char plex_user[128] = {0};
    char plex_exe[MAX_PATH * 2] = {0};
    wide_to_utf8(w_ha_ip, ha_ip, sizeof(ha_ip));
    wide_to_utf8(w_plex_user, plex_user, sizeof(plex_user));
    wide_to_utf8(w_plex_exe, plex_exe, sizeof(plex_exe));
    trim_ascii(ha_ip);
    trim_ascii(plex_user);
    trim_ascii(plex_exe);

    struct in_addr test_addr;
    if (inet_pton(AF_INET, ha_ip, &test_addr) != 1) {
        MessageBoxW(g_hwnd, L"Please enter a valid IPv4 address for Home Assistant (for example, 192.168.1.50).",
                    L"Invalid Home Assistant IP", MB_OK | MB_ICONWARNING);
        return false;
    }

    unsigned long port_ul = wcstoul(w_port, NULL, 10);
    if (port_ul < 1 || port_ul > 65535) {
        MessageBoxW(g_hwnd, L"Port must be between 1 and 65535.", L"Invalid Port", MB_OK | MB_ICONWARNING);
        return false;
    }
    uint16_t port = (uint16_t)port_ul;

    /* Preserve existing token on upgrade if valid */
    char token[128] = {0};
    read_existing_config(NULL, 0, NULL, 0, NULL, 0, NULL, 0, token, sizeof(token));
    if (strlen(token) < 16) {
        if (!generate_hex_token(token, sizeof(token))) {
            MessageBoxW(g_hwnd, L"Failed to generate random authentication token.", L"Install Error", MB_OK | MB_ICONERROR);
            return false;
        }
    }

    set_status(L"Stopping any existing service and tray icon...");
    stop_agent_service();
    terminate_processes_by_name(L"mc-ha-tray.exe");
    Sleep(400);

    set_status(L"Extracting binaries to C:\\Program Files\\MC-HA-Agent...");
    CreateDirectoryW(INSTALL_DIR_W, NULL);
    CreateDirectoryW(DATA_DIR_W, NULL);

    if (!extract_resource_to_file(IDR_AGENT_EXE, AGENT_DST_W)) {
        MessageBoxW(g_hwnd, L"Failed to write mc-ha-agent.exe to C:\\Program Files\\MC-HA-Agent.",
                    L"Install Error", MB_OK | MB_ICONERROR);
        return false;
    }
    if (install_tray && !extract_resource_to_file(IDR_TRAY_EXE, TRAY_DST_W)) {
        MessageBoxW(g_hwnd, L"Failed to write mc-ha-tray.exe to C:\\Program Files\\MC-HA-Agent.",
                    L"Install Error", MB_OK | MB_ICONERROR);
        return false;
    }

    /* Copy self to Program Files so Windows Settings -> Apps can invoke --uninstall */
    wchar_t self_path[MAX_PATH] = {0};
    if (GetModuleFileNameW(NULL, self_path, MAX_PATH) > 0 && _wcsicmp(self_path, SETUP_DST_W) != 0) {
        CopyFileW(self_path, SETUP_DST_W, FALSE);
    }

    set_status(L"Writing config.ini and locking permissions...");
    FILE *cf = _wfopen(CONFIG_PATH_W, L"wb");
    if (!cf) {
        MessageBoxW(g_hwnd, L"Failed to write C:\\ProgramData\\MC-HA-Agent\\config.ini.",
                    L"Install Error", MB_OK | MB_ICONERROR);
        return false;
    }
    fprintf(cf,
            "# MC Home Assistant Agent configuration\r\n"
            "bind_ip=0.0.0.0\r\n"
            "port=%u\r\n"
            "allowed_ip=%s\r\n"
            "auth_token=%s\r\n"
            "plex_exe=%s\r\n"
            "plex_user=%s\r\n"
            "reboot_delay_sec=3\r\n"
            "log_max_bytes=262144\r\n",
            (unsigned)port, ha_ip, token, plex_exe, plex_user);
    fclose(cf);

    wchar_t acl_cmd[512];
    _snwprintf(acl_cmd, 512,
               L"icacls.exe \"%s\" /inheritance:r /grant:r \"SYSTEM:(F)\" \"Administrators:(F)\"",
               CONFIG_PATH_W);
    run_hidden_cmd(NULL, acl_cmd, NULL);

    set_status(L"Configuring Windows Firewall rule...");
    wchar_t fw_del[256];
    _snwprintf(fw_del, 256, L"netsh.exe advfirewall firewall delete rule name=\"%s\"", FW_RULE_NAME_W);
    run_hidden_cmd(NULL, fw_del, NULL);

    wchar_t fw_add[512];
    _snwprintf(fw_add, 512,
               L"netsh.exe advfirewall firewall add rule name=\"%s\" dir=in action=allow protocol=TCP "
               L"localport=%u remoteip=%S profile=domain,private",
               FW_RULE_NAME_W, (unsigned)port, ha_ip);
    run_hidden_cmd(NULL, fw_add, NULL);

    set_status(L"Installing and starting MCHAAgent Windows Service...");
    wchar_t svc_cmd[MAX_PATH + 32];
    _snwprintf(svc_cmd, sizeof(svc_cmd) / sizeof(wchar_t), L"\"%s\" --install", AGENT_DST_W);
    DWORD exit_code = 1;
    if (!run_hidden_cmd(AGENT_DST_W, svc_cmd, &exit_code) || exit_code != 0) {
        MessageBoxW(g_hwnd, L"Failed to install MCHAAgent Windows Service.", L"Install Error", MB_OK | MB_ICONERROR);
        return false;
    }

    if (!start_agent_service()) {
        MessageBoxW(g_hwnd, L"MCHAAgent service installed but failed to start. Check C:\\ProgramData\\MC-HA-Agent\\agent.log.",
                    L"Service Error", MB_OK | MB_ICONERROR);
        return false;
    }

    register_uninstall_entry();

    if (install_tray) {
        set_status(L"Enabling and launching system tray icon...");
        HKEY hk = NULL;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_REG_W, 0, KEY_SET_VALUE, &hk) == ERROR_SUCCESS) {
            wchar_t run_val[MAX_PATH + 4];
            _snwprintf(run_val, sizeof(run_val) / sizeof(wchar_t), L"\"%s\"", TRAY_DST_W);
            RegSetValueExW(hk, RUN_VAL_W, 0, REG_SZ, (const BYTE *)run_val,
                           (DWORD)((wcslen(run_val) + 1) * sizeof(wchar_t)));
            RegCloseKey(hk);
        }
        ShellExecuteW(g_hwnd, L"open", TRAY_DST_W, NULL, INSTALL_DIR_W, SW_SHOWNORMAL);
    }

    set_status(L"Verifying local HTTP /status endpoint...");
    bool ok_http = verify_local_status(port, token);

    char local_ip[64] = {0};
    detect_local_ip_for_peer(ha_ip, local_ip, sizeof(local_ip));

    utf8_to_wide(token, g_last_token, sizeof(g_last_token) / sizeof(wchar_t));
    _snwprintf(
        g_last_ha_cmd, sizeof(g_last_ha_cmd) / sizeof(wchar_t),
        L"curl -fsSL https://raw.githubusercontent.com/bommerts/win-ha-agent/main/homeassistant/install.sh | "
        L"bash -s -- --host %S --port %u --token %S",
        local_ip, (unsigned)port, token
    );
    g_last_ha_cmd[(sizeof(g_last_ha_cmd) / sizeof(wchar_t)) - 1] = L'\0';

    wchar_t summary[1536];
    _snwprintf(
        summary, sizeof(summary) / sizeof(wchar_t),
        L"Installed and running! (Local /status check: %s)\r\n\r\n"
        L"Next step on Home Assistant (Terminal & SSH add-on), paste this command:\r\n"
        L"%s\r\n\r\n"
        L"Bearer Token: %s",
        ok_http ? L"OK" : L"Check agent.log",
        g_last_ha_cmd,
        g_last_token
    );
    SetWindowTextW(g_ed_output, summary);
    EnableWindow(g_btn_copy_cmd, TRUE);
    EnableWindow(g_btn_copy_tok, TRUE);
    EnableWindow(g_btn_uninstall, TRUE);
    SetWindowTextW(g_btn_install, L"Reinstall / Update");
    set_status(ok_http ? L"Installation complete! MCHAAgent is running." : L"Installed, but /status check did not return 200.");
    return true;
}

static bool do_uninstall(bool interactive_confirm) {
    if (interactive_confirm) {
        int ans = MessageBoxW(
            g_hwnd,
            L"Uninstall MC Home Assistant Agent service, tray icon, and firewall rule?",
            L"Confirm Uninstall",
            MB_YESNO | MB_ICONQUESTION
        );
        if (ans != IDYES) return false;
    }

    int purge = IDNO;
    if (GetFileAttributesW(DATA_DIR_W) != INVALID_FILE_ATTRIBUTES) {
        purge = MessageBoxW(
            g_hwnd,
            L"Also delete config.ini and logs in C:\\ProgramData\\MC-HA-Agent?",
            L"Remove Configuration Data?",
            MB_YESNO | MB_ICONQUESTION
        );
    }

    set_status(L"Stopping tray icon and removing auto-start...");
    terminate_processes_by_name(L"mc-ha-tray.exe");
    HKEY hk = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_REG_W, 0, KEY_SET_VALUE, &hk) == ERROR_SUCCESS) {
        RegDeleteValueW(hk, RUN_VAL_W);
        RegCloseKey(hk);
    }

    set_status(L"Stopping and removing MCHAAgent Windows Service...");
    if (GetFileAttributesW(AGENT_DST_W) != INVALID_FILE_ATTRIBUTES) {
        wchar_t cmd[MAX_PATH + 32];
        _snwprintf(cmd, sizeof(cmd) / sizeof(wchar_t), L"\"%s\" --uninstall", AGENT_DST_W);
        run_hidden_cmd(AGENT_DST_W, cmd, NULL);
    } else {
        stop_agent_service();
        SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
        if (scm) {
            SC_HANDLE svc = OpenServiceW(scm, SERVICE_NAME, DELETE);
            if (svc) {
                DeleteService(svc);
                CloseServiceHandle(svc);
            }
            CloseServiceHandle(scm);
        }
    }
    Sleep(500);

    set_status(L"Removing firewall rule and uninstall entry...");
    wchar_t fw_del[256];
    _snwprintf(fw_del, 256, L"netsh.exe advfirewall firewall delete rule name=\"%s\"", FW_RULE_NAME_W);
    run_hidden_cmd(NULL, fw_del, NULL);

    RegDeleteKeyW(HKEY_LOCAL_MACHINE, UNINSTALL_REG_W);

    DeleteFileW(AGENT_DST_W);
    DeleteFileW(TRAY_DST_W);

    if (purge == IDYES) {
        DeleteFileW(CONFIG_PATH_W);
        DeleteFileW(L"C:\\ProgramData\\MC-HA-Agent\\agent.log");
        DeleteFileW(L"C:\\ProgramData\\MC-HA-Agent\\agent.log.1");
        RemoveDirectoryW(DATA_DIR_W);
    }

    /* Check if running from Program Files; if so, schedule self-delete on exit */
    wchar_t self_path[MAX_PATH] = {0};
    bool running_from_install_dir = false;
    if (GetModuleFileNameW(NULL, self_path, MAX_PATH) > 0 && _wcsicmp(self_path, SETUP_DST_W) == 0) {
        running_from_install_dir = true;
    } else {
        DeleteFileW(SETUP_DST_W);
        RemoveDirectoryW(INSTALL_DIR_W);
    }

    if (g_ed_output) {
        SetWindowTextW(g_ed_output, L"MC Home Assistant Agent has been uninstalled.");
        EnableWindow(g_btn_copy_cmd, FALSE);
        EnableWindow(g_btn_copy_tok, FALSE);
        EnableWindow(g_btn_uninstall, FALSE);
        SetWindowTextW(g_btn_install, L"Install");
        set_status(L"Uninstall complete.");
    }

    if (running_from_install_dir) {
        wchar_t cleanup[512];
        _snwprintf(cleanup, 512,
                   L"cmd.exe /c ping -n 3 127.0.0.1 >nul & del /f /q \"%s\" & rmdir /q \"%s\"",
                   SETUP_DST_W, INSTALL_DIR_W);
        STARTUPINFOW si;
        memset(&si, 0, sizeof(si));
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi;
        memset(&pi, 0, sizeof(pi));
        if (CreateProcessW(NULL, cleanup, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
    return true;
}

/* --------------------------------------------------------------------------
 * Win32 GUI setup
 * -------------------------------------------------------------------------- */

static void create_controls(HWND hwnd) {
    HINSTANCE hi = GetModuleHandleW(NULL);

    g_font_ui = CreateFontW(-scale_px(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    g_font_title = CreateFontW(-scale_px(20), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    g_font_mono = CreateFontW(-scale_px(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");

    int pad = scale_px(20);
    int w_win = scale_px(560);
    int lbl_w = scale_px(135);
    int ed_x = pad + lbl_w + scale_px(8);
    int ed_w = w_win - ed_x - pad - scale_px(16);
    int row_h = scale_px(26);
    int y = scale_px(16);

    HWND hTitle = CreateWindowW(L"STATIC", L"MC Home Assistant Agent Setup",
                                WS_CHILD | WS_VISIBLE,
                                pad, y, w_win - 2 * pad, scale_px(28), hwnd, NULL, hi, NULL);
    SendMessageW(hTitle, WM_SETFONT, (WPARAM)g_font_title, TRUE);
    y += scale_px(30);

    HWND hSub = CreateWindowW(L"STATIC",
                              L"One-click installer for the background Windows service and system tray icon (v" APP_VERSION L").",
                              WS_CHILD | WS_VISIBLE,
                              pad, y, w_win - 2 * pad, scale_px(20), hwnd, NULL, hi, NULL);
    SendMessageW(hSub, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
    y += scale_px(32);

    /* Row 1: Home Assistant IP */
    HWND l1 = CreateWindowW(L"STATIC", L"Home Assistant IP:", WS_CHILD | WS_VISIBLE,
                            pad, y + scale_px(4), lbl_w, row_h, hwnd, NULL, hi, NULL);
    SendMessageW(l1, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
    g_ed_ha_ip = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                 ed_x, y, scale_px(200), row_h, hwnd, (HMENU)IDC_EDIT_HA_IP, hi, NULL);
    SendMessageW(g_ed_ha_ip, WM_SETFONT, (WPARAM)g_font_ui, TRUE);

    HWND lPort = CreateWindowW(L"STATIC", L"Port:", WS_CHILD | WS_VISIBLE,
                               ed_x + scale_px(218), y + scale_px(4), scale_px(40), row_h, hwnd, NULL, hi, NULL);
    SendMessageW(lPort, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
    g_ed_port = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"8765", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_NUMBER,
                                ed_x + scale_px(262), y, scale_px(76), row_h, hwnd, (HMENU)IDC_EDIT_PORT, hi, NULL);
    SendMessageW(g_ed_port, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
    y += scale_px(36);

    /* Row 2: Plex User */
    HWND l2 = CreateWindowW(L"STATIC", L"Plex Windows User:", WS_CHILD | WS_VISIBLE,
                            pad, y + scale_px(4), lbl_w, row_h, hwnd, NULL, hi, NULL);
    SendMessageW(l2, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
    g_ed_plex_user = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                     ed_x, y, scale_px(200), row_h, hwnd, (HMENU)IDC_EDIT_PLEX_USER, hi, NULL);
    SendMessageW(g_ed_plex_user, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
    y += scale_px(36);

    /* Row 3: Plex Path */
    HWND l3 = CreateWindowW(L"STATIC", L"Plex Executable:", WS_CHILD | WS_VISIBLE,
                            pad, y + scale_px(4), lbl_w, row_h, hwnd, NULL, hi, NULL);
    SendMessageW(l3, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
    g_ed_plex_exe = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", DEFAULT_PLEX_EXE_W,
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                    ed_x, y, ed_w, row_h, hwnd, (HMENU)IDC_EDIT_PLEX_EXE, hi, NULL);
    SendMessageW(g_ed_plex_exe, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
    y += scale_px(36);

    /* Checkbox */
    g_chk_tray = CreateWindowW(L"BUTTON", L"Install and auto-start Windows system tray icon",
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                               ed_x, y, ed_w, scale_px(24), hwnd, (HMENU)IDC_CHK_TRAY, hi, NULL);
    SendMessageW(g_chk_tray, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
    SendMessageW(g_chk_tray, BM_SETCHECK, BST_CHECKED, 0);
    y += scale_px(36);

    /* Action Buttons */
    bool already = is_installed_now();
    g_btn_install = CreateWindowW(L"BUTTON", already ? L"Reinstall / Update" : L"Install",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                  pad, y, scale_px(150), scale_px(34), hwnd, (HMENU)IDC_BTN_INSTALL, hi, NULL);
    SendMessageW(g_btn_install, WM_SETFONT, (WPARAM)g_font_ui, TRUE);

    g_btn_uninstall = CreateWindowW(L"BUTTON", L"Uninstall",
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                    pad + scale_px(162), y, scale_px(110), scale_px(34), hwnd, (HMENU)IDC_BTN_UNINSTALL, hi, NULL);
    SendMessageW(g_btn_uninstall, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
    EnableWindow(g_btn_uninstall, already ? TRUE : FALSE);

    HWND hClose = CreateWindowW(L"BUTTON", L"Close",
                                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                w_win - pad - scale_px(110) - scale_px(16), y, scale_px(110), scale_px(34),
                                hwnd, (HMENU)IDC_BTN_CLOSE, hi, NULL);
    SendMessageW(hClose, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
    y += scale_px(44);

    /* Status label */
    g_lbl_status = CreateWindowW(L"STATIC",
                                 already ? L"Existing installation detected. Click Reinstall / Update or Uninstall."
                                         : L"Ready to install. Home Assistant IP was auto-detected if available.",
                                 WS_CHILD | WS_VISIBLE,
                                 pad, y, w_win - 2 * pad - scale_px(16), scale_px(22),
                                 hwnd, (HMENU)IDC_LBL_STATUS, hi, NULL);
    SendMessageW(g_lbl_status, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
    y += scale_px(26);

    /* Output box */
    g_ed_output = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                  WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL,
                                  pad, y, w_win - 2 * pad - scale_px(16), scale_px(120),
                                  hwnd, (HMENU)IDC_EDIT_OUTPUT, hi, NULL);
    SendMessageW(g_ed_output, WM_SETFONT, (WPARAM)g_font_mono, TRUE);
    y += scale_px(130);

    /* Copy buttons */
    g_btn_copy_cmd = CreateWindowW(L"BUTTON", L"Copy Home Assistant Command",
                                   WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                   pad, y, scale_px(220), scale_px(30), hwnd, (HMENU)IDC_BTN_COPY_CMD, hi, NULL);
    SendMessageW(g_btn_copy_cmd, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
    EnableWindow(g_btn_copy_cmd, FALSE);

    g_btn_copy_tok = CreateWindowW(L"BUTTON", L"Copy Token",
                                   WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                   pad + scale_px(232), y, scale_px(115), scale_px(30), hwnd, (HMENU)IDC_BTN_COPY_TOKEN, hi, NULL);
    SendMessageW(g_btn_copy_tok, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
    EnableWindow(g_btn_copy_tok, FALSE);

    /* Pre-fill fields */
    wchar_t ha_ip[64]      = L"";
    wchar_t port_s[16]     = L"8765";
    wchar_t plex_user[128] = L"";
    wchar_t plex_exe[MAX_PATH] = DEFAULT_PLEX_EXE_W;

    get_interactive_username(plex_user, 128);
    resolve_ha_ip(ha_ip, 64);
    read_existing_config(ha_ip, 64, port_s, 16, plex_user, 128, plex_exe, MAX_PATH, NULL, 0);

    SetWindowTextW(g_ed_ha_ip, ha_ip);
    SetWindowTextW(g_ed_port, port_s);
    SetWindowTextW(g_ed_plex_user, plex_user);
    SetWindowTextW(g_ed_plex_exe, plex_exe);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE:
            g_hwnd = hwnd;
            create_controls(hwnd);
            return 0;

        case WM_CTLCOLORSTATIC: {
            HDC hdc = (HDC)wParam;
            SetBkMode(hdc, TRANSPARENT);
            return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
        }

        case WM_COMMAND: {
            WORD id = LOWORD(wParam);
            if (id == IDC_BTN_INSTALL) {
                EnableWindow(g_btn_install, FALSE);
                do_install();
                EnableWindow(g_btn_install, TRUE);
            } else if (id == IDC_BTN_UNINSTALL) {
                do_uninstall(true);
            } else if (id == IDC_BTN_COPY_CMD) {
                copy_to_clipboard(hwnd, g_last_ha_cmd);
                set_status(L"Copied Home Assistant install command to clipboard.");
            } else if (id == IDC_BTN_COPY_TOKEN) {
                copy_to_clipboard(hwnd, g_last_token);
                set_status(L"Copied Bearer token to clipboard.");
            } else if (id == IDC_BTN_CLOSE) {
                DestroyWindow(hwnd);
            }
            return 0;
        }

        case WM_DESTROY:
            if (g_font_ui)    DeleteObject(g_font_ui);
            if (g_font_title) DeleteObject(g_font_title);
            if (g_font_mono)  DeleteObject(g_font_mono);
            PostQuitMessage(0);
            return 0;

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR lpCmdLine, int nCmdShow) {
    (void)hPrev;

    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof(icc);
    icc.dwICC  = ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    /* Direct uninstall mode when invoked from Windows Settings -> Apps */
    if (lpCmdLine && wcsstr(lpCmdLine, L"--uninstall") != NULL) {
        if (do_uninstall(true)) {
            MessageBoxW(NULL, L"MC Home Assistant Agent has been uninstalled.",
                        L"Uninstall Complete", MB_OK | MB_ICONINFORMATION);
        }
        return 0;
    }

    HDC hdc = GetDC(NULL);
    if (hdc) {
        g_dpi = GetDeviceCaps(hdc, LOGPIXELSX);
        ReleaseDC(NULL, hdc);
    }

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = wnd_proc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = WND_CLASS_W;
    wc.hIcon         = LoadIconW(NULL, IDI_APPLICATION);
    if (!RegisterClassExW(&wc)) {
        return 1;
    }

    int win_w = scale_px(560);
    int win_h = scale_px(500);
    int sx = (GetSystemMetrics(SM_CXSCREEN) - win_w) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - win_h) / 2;

    HWND hwnd = CreateWindowExW(
        0,
        WND_CLASS_W,
        L"MC Home Assistant Agent Setup v" APP_VERSION,
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        sx, sy, win_w, win_h,
        NULL, NULL, hInst, NULL
    );
    if (!hwnd) {
        return 1;
    }

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return 0;
}
