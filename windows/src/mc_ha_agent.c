/*
 * mc_ha_agent.c - Lightweight pure C17 Windows Service for Home Assistant.
 *
 * Exposes a small LAN HTTP API restricted by IP and Bearer token:
 *   GET  /status       - Online check, Plex running status, uptime, boot time, CPU, memory
 *   POST /reboot       - Clean forced Windows reboot (works from LocalSystem at login screen)
 *   POST /restart-plex - Stops and relaunches Plex Media Server inside the configured user session
 *
 * Build with MSVC (x64):
 *   cl /nologo /TC /std:c17 /O2 /W4 /WX /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN ^
 *      mc_ha_agent.c /Fe:mc-ha-agent.exe ^
 *      ws2_32.lib advapi32.lib wtsapi32.lib userenv.lib
 */

#define _CRT_SECURE_NO_WARNINGS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <tlhelp32.h>
#include <wtsapi32.h>
#include <userenv.h>

#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SERVICE_NAME        L"MCHAAgent"
#define SERVICE_DISPLAY     L"MC Home Assistant Agent"
#define SERVICE_DESC        L"Lightweight HTTP agent for Home Assistant monitoring and reboot control."

#define DATA_DIR_W          L"C:\\ProgramData\\MC-HA-Agent"
#define CONFIG_PATH_W       L"C:\\ProgramData\\MC-HA-Agent\\config.ini"
#define LOG_PATH_W          L"C:\\ProgramData\\MC-HA-Agent\\agent.log"
#define LOG_BACKUP_PATH_W   L"C:\\ProgramData\\MC-HA-Agent\\agent.log.1"

#define DEFAULT_BIND_IP     "0.0.0.0"
#define DEFAULT_PORT        8765
#define DEFAULT_ALLOWED_IP  "127.0.0.1"
#define DEFAULT_PLEX_EXE    L"C:\\Program Files\\Plex\\Plex Media Server\\Plex Media Server.exe"
#define DEFAULT_PLEX_USER   L"admin"
#define DEFAULT_REBOOT_SEC  3
#define DEFAULT_LOG_MAX     (256U * 1024U)
#define MIN_LOG_MAX         (16U * 1024U)
#define MAX_LOG_MAX         (4U * 1024U * 1024U)

#define MAX_REQ_SIZE        4096
#define COOLDOWN_MS         10000ULL

typedef struct {
    char     bind_ip[64];
    uint16_t port;
    char     allowed_ip[64];
    char     auth_token[256];
    wchar_t  plex_exe[MAX_PATH];
    wchar_t  plex_user[128];
    uint32_t reboot_delay_sec;
    uint32_t log_max_bytes;
} AgentConfig;

typedef struct {
    bool     initialized;
    uint64_t prev_idle;
    uint64_t prev_kernel;
    uint64_t prev_user;
    double   cpu_percent;
} CpuSampler;

static AgentConfig           g_cfg;
static CpuSampler            g_cpu;
static CRITICAL_SECTION      g_log_lock;
static bool                  g_log_lock_ready = false;
static bool                  g_console_mode   = false;
static HANDLE                g_stop_event     = NULL;
static SERVICE_STATUS        g_svc_status;
static SERVICE_STATUS_HANDLE g_svc_handle     = NULL;
static ULONGLONG             g_last_reboot_ms = 0;
static ULONGLONG             g_last_plex_ms   = 0;

/* --------------------------------------------------------------------------
 * Logging (strictly size-capped with 1 rotating backup)
 * -------------------------------------------------------------------------- */

static void ensure_data_dir(void) {
    CreateDirectoryW(DATA_DIR_W, NULL);
}

static void rotate_log_if_needed(void) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(LOG_PATH_W, GetFileExInfoStandard, &fad)) {
        return;
    }
    uint64_t size = ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
    uint32_t limit = g_cfg.log_max_bytes ? g_cfg.log_max_bytes : DEFAULT_LOG_MAX;
    if (size >= (uint64_t)limit) {
        MoveFileExW(LOG_PATH_W, LOG_BACKUP_PATH_W, MOVEFILE_REPLACE_EXISTING);
    }
}

static void log_msg(const char *level, const char *fmt, ...) {
    SYSTEMTIME st;
    GetLocalTime(&st);

    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    char line[1200];
    int n = snprintf(
        line, sizeof(line),
        "%04u-%02u-%02u %02u:%02u:%02u [%s] %s\r\n",
        (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
        (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond,
        level, msg
    );
    if (n <= 0) {
        return;
    }

    if (g_log_lock_ready) {
        EnterCriticalSection(&g_log_lock);
    }

    if (g_console_mode) {
        fwrite(line, 1, (size_t)n, stdout);
        fflush(stdout);
    }

    ensure_data_dir();
    rotate_log_if_needed();

    HANDLE h = CreateFileW(
        LOG_PATH_W,
        FILE_APPEND_DATA,
        FILE_SHARE_READ,
        NULL,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );
    if (h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(h, line, (DWORD)n, &written, NULL);
        CloseHandle(h);
    }

    if (g_log_lock_ready) {
        LeaveCriticalSection(&g_log_lock);
    }
}

/* --------------------------------------------------------------------------
 * Helpers
 * -------------------------------------------------------------------------- */

static void trim_ascii(char *s) {
    char *start = s;
    while (*start && isspace((unsigned char)*start)) {
        start++;
    }
    if (start != s) {
        memmove(s, start, strlen(start) + 1);
    }
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
}

static bool ascii_ieq(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return false;
        }
        a++;
        b++;
    }
    return (*a == '\0' && *b == '\0');
}

static bool ct_streq(const char *a, const char *b) {
    size_t la = strlen(a);
    size_t lb = strlen(b);
    size_t max_len = (la > lb) ? la : lb;
    unsigned char diff = (unsigned char)(la != lb);
    for (size_t i = 0; i < max_len; i++) {
        unsigned char ca = (i < la) ? (unsigned char)a[i] : 0;
        unsigned char cb = (i < lb) ? (unsigned char)b[i] : 0;
        diff |= (unsigned char)(ca ^ cb);
    }
    return diff == 0;
}

static void utf8_to_wide(const char *src, wchar_t *dst, size_t dst_count) {
    if (dst_count == 0) {
        return;
    }
    int r = MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, (int)dst_count);
    if (r <= 0) {
        dst[0] = L'\0';
    } else {
        dst[dst_count - 1] = L'\0';
    }
}

static void json_escape(const char *src, char *dst, size_t dst_size) {
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 2 < dst_size; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (j + 3 >= dst_size) break;
            dst[j++] = '\\';
            dst[j++] = (char)c;
        } else if (c >= 0x20 && c < 0x7f) {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
}

/* --------------------------------------------------------------------------
 * Configuration loading
 * -------------------------------------------------------------------------- */

static void set_default_config(AgentConfig *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    snprintf(cfg->bind_ip, sizeof(cfg->bind_ip), "%s", DEFAULT_BIND_IP);
    cfg->port = DEFAULT_PORT;
    snprintf(cfg->allowed_ip, sizeof(cfg->allowed_ip), "%s", DEFAULT_ALLOWED_IP);
    cfg->auth_token[0] = '\0';
    wcsncpy(cfg->plex_exe, DEFAULT_PLEX_EXE, MAX_PATH - 1);
    wcsncpy(cfg->plex_user, DEFAULT_PLEX_USER, (sizeof(cfg->plex_user) / sizeof(wchar_t)) - 1);
    cfg->reboot_delay_sec = DEFAULT_REBOOT_SEC;
    cfg->log_max_bytes = DEFAULT_LOG_MAX;
}

static bool load_config(AgentConfig *cfg) {
    set_default_config(cfg);

    FILE *f = _wfopen(CONFIG_PATH_W, L"rb");
    if (!f) {
        log_msg("ERR", "Config file not found: C:\\ProgramData\\MC-HA-Agent\\config.ini");
        return false;
    }

    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        trim_ascii(line);
        if (line[0] == '\0' || line[0] == '#' || line[0] == ';') {
            continue;
        }
        char *eq = strchr(line, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        trim_ascii(key);
        trim_ascii(val);

        if (ascii_ieq(key, "bind_ip")) {
            snprintf(cfg->bind_ip, sizeof(cfg->bind_ip), "%s", val);
        } else if (ascii_ieq(key, "port")) {
            unsigned long p = strtoul(val, NULL, 10);
            if (p >= 1 && p <= 65535) {
                cfg->port = (uint16_t)p;
            }
        } else if (ascii_ieq(key, "allowed_ip")) {
            snprintf(cfg->allowed_ip, sizeof(cfg->allowed_ip), "%s", val);
        } else if (ascii_ieq(key, "auth_token")) {
            snprintf(cfg->auth_token, sizeof(cfg->auth_token), "%s", val);
        } else if (ascii_ieq(key, "plex_exe")) {
            utf8_to_wide(val, cfg->plex_exe, MAX_PATH);
        } else if (ascii_ieq(key, "plex_user")) {
            utf8_to_wide(val, cfg->plex_user, sizeof(cfg->plex_user) / sizeof(wchar_t));
        } else if (ascii_ieq(key, "reboot_delay_sec")) {
            unsigned long d = strtoul(val, NULL, 10);
            if (d <= 60) {
                cfg->reboot_delay_sec = (uint32_t)d;
            }
        } else if (ascii_ieq(key, "log_max_bytes")) {
            unsigned long m = strtoul(val, NULL, 10);
            if (m < MIN_LOG_MAX) m = MIN_LOG_MAX;
            if (m > MAX_LOG_MAX) m = MAX_LOG_MAX;
            cfg->log_max_bytes = (uint32_t)m;
        }
    }

    fclose(f);

    if (strlen(cfg->auth_token) < 16) {
        log_msg("ERR", "auth_token is missing or shorter than 16 characters in config.ini");
        return false;
    }
    return true;
}

/* --------------------------------------------------------------------------
 * System metrics & process helpers
 * -------------------------------------------------------------------------- */

static uint64_t ft_to_u64(FILETIME ft) {
    return ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
}

static void update_cpu_sample(CpuSampler *s) {
    FILETIME ft_idle, ft_kernel, ft_user;
    if (!GetSystemTimes(&ft_idle, &ft_kernel, &ft_user)) {
        return;
    }
    uint64_t idle   = ft_to_u64(ft_idle);
    uint64_t kernel = ft_to_u64(ft_kernel);
    uint64_t user   = ft_to_u64(ft_user);

    if (s->initialized) {
        uint64_t d_idle   = idle   - s->prev_idle;
        uint64_t d_kernel = kernel - s->prev_kernel;
        uint64_t d_user   = user   - s->prev_user;
        uint64_t total    = d_kernel + d_user;
        if (total > 0) {
            uint64_t busy = (total > d_idle) ? (total - d_idle) : 0;
            double pct = (100.0 * (double)busy) / (double)total;
            if (pct < 0.0) pct = 0.0;
            if (pct > 100.0) pct = 100.0;
            s->cpu_percent = pct;
        }
    } else {
        s->initialized = true;
        s->cpu_percent = 0.0;
    }

    s->prev_idle   = idle;
    s->prev_kernel = kernel;
    s->prev_user   = user;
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

static bool find_user_session_id(const wchar_t *username, DWORD *out_sid) {
    PWTS_SESSION_INFOW sessions = NULL;
    DWORD count = 0;
    if (!WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions, &count)) {
        return false;
    }

    bool found_active = false;
    bool found_disc   = false;
    DWORD active_sid  = 0;
    DWORD disc_sid    = 0;

    for (DWORD i = 0; i < count; i++) {
        DWORD sid = sessions[i].SessionId;
        if (sid == 0) {
            continue;
        }
        LPWSTR uname = NULL;
        DWORD bytes = 0;
        if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sid, WTSUserName, &uname, &bytes)) {
            if (uname && _wcsicmp(uname, username) == 0) {
                if (sessions[i].State == WTSActive) {
                    active_sid = sid;
                    found_active = true;
                } else if (sessions[i].State == WTSDisconnected && !found_disc) {
                    disc_sid = sid;
                    found_disc = true;
                }
            }
            if (uname) {
                WTSFreeMemory(uname);
            }
        }
    }

    WTSFreeMemory(sessions);

    if (found_active) {
        *out_sid = active_sid;
        return true;
    }
    if (found_disc) {
        *out_sid = disc_sid;
        return true;
    }
    return false;
}

static bool restart_plex(const AgentConfig *cfg, DWORD *out_pid, char *err_buf, size_t err_size) {
    *out_pid = 0;
    err_buf[0] = '\0';

    DWORD target_sid = 0;
    if (!find_user_session_id(cfg->plex_user, &target_sid)) {
        snprintf(err_buf, err_size, "No logged-in session found for configured plex_user");
        log_msg("ERR", "restart-plex failed: %s", err_buf);
        return false;
    }

    log_msg("INF", "Stopping Plex Media Server processes...");
    terminate_processes_by_name(L"Plex Media Server.exe");
    terminate_processes_by_name(L"Plex Tuner Service.exe");
    Sleep(1500);

    HANDLE hUserToken = NULL;
    if (!WTSQueryUserToken(target_sid, &hUserToken)) {
        DWORD e = GetLastError();
        snprintf(err_buf, err_size, "WTSQueryUserToken failed (err=%lu)", (unsigned long)e);
        log_msg("ERR", "restart-plex failed: %s", err_buf);
        return false;
    }

    HANDLE hPrimary = NULL;
    if (!DuplicateTokenEx(
            hUserToken,
            MAXIMUM_ALLOWED,
            NULL,
            SecurityIdentification,
            TokenPrimary,
            &hPrimary)) {
        DWORD e = GetLastError();
        CloseHandle(hUserToken);
        snprintf(err_buf, err_size, "DuplicateTokenEx failed (err=%lu)", (unsigned long)e);
        log_msg("ERR", "restart-plex failed: %s", err_buf);
        return false;
    }
    CloseHandle(hUserToken);

    LPVOID env = NULL;
    if (!CreateEnvironmentBlock(&env, hPrimary, FALSE)) {
        DWORD e = GetLastError();
        CloseHandle(hPrimary);
        snprintf(err_buf, err_size, "CreateEnvironmentBlock failed (err=%lu)", (unsigned long)e);
        log_msg("ERR", "restart-plex failed: %s", err_buf);
        return false;
    }

    /* Extract working directory from plex_exe */
    wchar_t work_dir[MAX_PATH];
    wcsncpy(work_dir, cfg->plex_exe, MAX_PATH - 1);
    work_dir[MAX_PATH - 1] = L'\0';
    wchar_t *last_slash = wcsrchr(work_dir, L'\\');
    if (last_slash) {
        *last_slash = L'\0';
    }

    wchar_t cmd_line[MAX_PATH + 8];
    _snwprintf(cmd_line, sizeof(cmd_line) / sizeof(wchar_t), L"\"%s\"", cfg->plex_exe);
    cmd_line[(sizeof(cmd_line) / sizeof(wchar_t)) - 1] = L'\0';

    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.lpDesktop = L"winsta0\\default";

    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));

    BOOL ok = CreateProcessAsUserW(
        hPrimary,
        cfg->plex_exe,
        cmd_line,
        NULL,
        NULL,
        FALSE,
        CREATE_UNICODE_ENVIRONMENT | NORMAL_PRIORITY_CLASS,
        env,
        last_slash ? work_dir : NULL,
        &si,
        &pi
    );
    DWORD create_err = ok ? 0 : GetLastError();

    DestroyEnvironmentBlock(env);
    CloseHandle(hPrimary);

    if (!ok) {
        snprintf(err_buf, err_size, "CreateProcessAsUserW failed (err=%lu)", (unsigned long)create_err);
        log_msg("ERR", "restart-plex failed: %s", err_buf);
        return false;
    }

    *out_pid = pi.dwProcessId;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    Sleep(1000);
    bool running = is_process_running_w(L"Plex Media Server.exe");
    log_msg("INF", "Plex Media Server launched in session %lu (pid=%lu, running=%s)",
            (unsigned long)target_sid, (unsigned long)*out_pid, running ? "true" : "false");
    return running;
}

static bool trigger_reboot(uint32_t delay_sec) {
    HANDLE hToken = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken)) {
        log_msg("ERR", "OpenProcessToken failed for reboot (err=%lu)", (unsigned long)GetLastError());
        return false;
    }

    TOKEN_PRIVILEGES tp;
    memset(&tp, 0, sizeof(tp));
    if (!LookupPrivilegeValueW(NULL, SE_SHUTDOWN_NAME, &tp.Privileges[0].Luid)) {
        log_msg("ERR", "LookupPrivilegeValueW(SE_SHUTDOWN_NAME) failed (err=%lu)", (unsigned long)GetLastError());
        CloseHandle(hToken);
        return false;
    }

    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    AdjustTokenPrivileges(hToken, FALSE, &tp, 0, NULL, NULL);
    DWORD adj_err = GetLastError();
    CloseHandle(hToken);
    if (adj_err != ERROR_SUCCESS) {
        log_msg("ERR", "AdjustTokenPrivileges failed (err=%lu)", (unsigned long)adj_err);
        return false;
    }

    BOOL ok = InitiateSystemShutdownExW(
        NULL,
        L"Reboot requested from Home Assistant",
        (DWORD)delay_sec,
        TRUE,  /* Force apps closed */
        TRUE,  /* Reboot after shutdown */
        SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_MINOR_MAINTENANCE | SHTDN_REASON_FLAG_PLANNED
    );
    if (!ok) {
        log_msg("ERR", "InitiateSystemShutdownExW failed (err=%lu)", (unsigned long)GetLastError());
        return false;
    }
    log_msg("INF", "System reboot initiated (delay=%u sec)", (unsigned)delay_sec);
    return true;
}

static void build_status_json(char *buf, size_t buf_size) {
    char host_raw[128] = "MC";
    DWORD host_len = (DWORD)(sizeof(host_raw) - 1);
    if (GetComputerNameA(host_raw, &host_len)) {
        host_raw[host_len] = '\0';
    }
    char host_esc[256];
    json_escape(host_raw, host_esc, sizeof(host_esc));

    MEMORYSTATUSEX ms;
    memset(&ms, 0, sizeof(ms));
    ms.dwLength = sizeof(ms);
    double mem_pct = 0.0;
    double mem_used_gb = 0.0;
    double mem_total_gb = 0.0;
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0) {
        uint64_t used = ms.ullTotalPhys - ms.ullAvailPhys;
        mem_pct = (100.0 * (double)used) / (double)ms.ullTotalPhys;
        mem_used_gb = (double)used / (1024.0 * 1024.0 * 1024.0);
        mem_total_gb = (double)ms.ullTotalPhys / (1024.0 * 1024.0 * 1024.0);
    }

    uint64_t up_ms = GetTickCount64();
    uint64_t up_sec = up_ms / 1000ULL;

    FILETIME ft_now;
    GetSystemTimeAsFileTime(&ft_now);
    uint64_t now_100ns = ft_to_u64(ft_now);
    uint64_t up_100ns = up_ms * 10000ULL;
    uint64_t boot_100ns = (now_100ns > up_100ns) ? (now_100ns - up_100ns) : 0;
    FILETIME ft_boot;
    ft_boot.dwLowDateTime  = (DWORD)(boot_100ns & 0xFFFFFFFFULL);
    ft_boot.dwHighDateTime = (DWORD)(boot_100ns >> 32);

    SYSTEMTIME st_boot;
    memset(&st_boot, 0, sizeof(st_boot));
    FileTimeToSystemTime(&ft_boot, &st_boot);

    char boot_iso[32];
    snprintf(
        boot_iso, sizeof(boot_iso),
        "%04u-%02u-%02uT%02u:%02u:%02uZ",
        (unsigned)st_boot.wYear, (unsigned)st_boot.wMonth, (unsigned)st_boot.wDay,
        (unsigned)st_boot.wHour, (unsigned)st_boot.wMinute, (unsigned)st_boot.wSecond
    );

    bool plex_running = is_process_running_w(L"Plex Media Server.exe");

    snprintf(
        buf, buf_size,
        "{"
        "\"status\":\"online\","
        "\"hostname\":\"%s\","
        "\"plex_running\":%s,"
        "\"uptime_seconds\":%llu,"
        "\"boot_time\":\"%s\","
        "\"cpu_percent\":%.1f,"
        "\"memory_percent\":%.1f,"
        "\"memory_used_gb\":%.2f,"
        "\"memory_total_gb\":%.2f"
        "}",
        host_esc,
        plex_running ? "true" : "false",
        (unsigned long long)up_sec,
        boot_iso,
        g_cpu.cpu_percent,
        mem_pct,
        mem_used_gb,
        mem_total_gb
    );
}

/* --------------------------------------------------------------------------
 * HTTP handling
 * -------------------------------------------------------------------------- */

static void send_http_json(SOCKET s, int code, const char *reason, const char *body) {
    char resp[2048];
    size_t body_len = strlen(body);
    int n = snprintf(
        resp, sizeof(resp),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n"
        "\r\n"
        "%s",
        code, reason, body_len, body
    );
    if (n <= 0) {
        return;
    }
    int sent = 0;
    while (sent < n) {
        int r = send(s, resp + sent, n - sent, 0);
        if (r <= 0) {
            break;
        }
        sent += r;
    }
}

static bool check_bearer_auth(const char *headers, const char *expected_token) {
    const char *p = headers;
    while (p && *p) {
        const char *eol = strstr(p, "\r\n");
        size_t line_len = eol ? (size_t)(eol - p) : strlen(p);
        if (line_len == 0) {
            break;
        }
        if (line_len < 512) {
            char line[512];
            memcpy(line, p, line_len);
            line[line_len] = '\0';

            char *colon = strchr(line, ':');
            if (colon) {
                *colon = '\0';
                char *hname = line;
                char *hval = colon + 1;
                trim_ascii(hname);
                trim_ascii(hval);
                if (ascii_ieq(hname, "Authorization")) {
                    if (_strnicmp(hval, "Bearer ", 7) == 0) {
                        char *tok = hval + 7;
                        trim_ascii(tok);
                        return ct_streq(tok, expected_token);
                    }
                }
            }
        }
        if (!eol) {
            break;
        }
        p = eol + 2;
    }
    return false;
}

static bool is_ip_allowed(const char *peer_ip, const char *allowed_ip) {
    if (strcmp(peer_ip, "127.0.0.1") == 0) {
        return true;
    }
    if (allowed_ip[0] == '\0') {
        return true;
    }
    return strcmp(peer_ip, allowed_ip) == 0;
}

static void handle_client(SOCKET client, const char *peer_ip) {
    DWORD timeout_ms = 3000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout_ms, sizeof(timeout_ms));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout_ms, sizeof(timeout_ms));

    if (!is_ip_allowed(peer_ip, g_cfg.allowed_ip)) {
        log_msg("WRN", "Rejected connection from unauthorized IP: %s", peer_ip);
        send_http_json(client, 403, "Forbidden", "{\"ok\":false,\"error\":\"forbidden\"}");
        closesocket(client);
        return;
    }

    char buf[MAX_REQ_SIZE];
    int total = 0;
    while (total < (int)sizeof(buf) - 1) {
        int r = recv(client, buf + total, (int)sizeof(buf) - 1 - total, 0);
        if (r <= 0) {
            break;
        }
        total += r;
        buf[total] = '\0';
        if (strstr(buf, "\r\n\r\n") != NULL) {
            break;
        }
    }

    if (total <= 0) {
        closesocket(client);
        return;
    }

    char *first_eol = strstr(buf, "\r\n");
    if (!first_eol) {
        send_http_json(client, 400, "Bad Request", "{\"ok\":false,\"error\":\"malformed_request\"}");
        closesocket(client);
        return;
    }

    *first_eol = '\0';
    char method[16] = {0};
    char path[256]  = {0};
    if (sscanf(buf, "%15s %255s", method, path) != 2) {
        send_http_json(client, 400, "Bad Request", "{\"ok\":false,\"error\":\"bad_request_line\"}");
        closesocket(client);
        return;
    }

    const char *headers = first_eol + 2;
    if (!check_bearer_auth(headers, g_cfg.auth_token)) {
        log_msg("WRN", "Unauthorized %s %s from %s", method, path, peer_ip);
        send_http_json(client, 401, "Unauthorized", "{\"ok\":false,\"error\":\"unauthorized\"}");
        closesocket(client);
        return;
    }

    /* Strip optional query string from path */
    char *q = strchr(path, '?');
    if (q) {
        *q = '\0';
    }

    if (strcmp(path, "/status") == 0) {
        if (strcmp(method, "GET") != 0) {
            send_http_json(client, 405, "Method Not Allowed", "{\"ok\":false,\"error\":\"method_not_allowed\"}");
            closesocket(client);
            return;
        }
        char json[1024];
        build_status_json(json, sizeof(json));
        send_http_json(client, 200, "OK", json);
        closesocket(client);
        return;
    }

    if (strcmp(path, "/reboot") == 0) {
        if (strcmp(method, "POST") != 0) {
            send_http_json(client, 405, "Method Not Allowed", "{\"ok\":false,\"error\":\"method_not_allowed\"}");
            closesocket(client);
            return;
        }
        ULONGLONG now = GetTickCount64();
        if (g_last_reboot_ms != 0 && (now - g_last_reboot_ms) < COOLDOWN_MS) {
            send_http_json(client, 202, "Accepted", "{\"ok\":true,\"action\":\"reboot\",\"already_in_progress\":true}");
            closesocket(client);
            return;
        }
        g_last_reboot_ms = now;
        log_msg("INF", "POST /reboot accepted from %s", peer_ip);

        char body[160];
        snprintf(body, sizeof(body), "{\"ok\":true,\"action\":\"reboot\",\"delay_seconds\":%u}",
                 (unsigned)g_cfg.reboot_delay_sec);
        send_http_json(client, 202, "Accepted", body);
        shutdown(client, SD_SEND);
        closesocket(client);

        trigger_reboot(g_cfg.reboot_delay_sec);
        return;
    }

    if (strcmp(path, "/restart-plex") == 0) {
        if (strcmp(method, "POST") != 0) {
            send_http_json(client, 405, "Method Not Allowed", "{\"ok\":false,\"error\":\"method_not_allowed\"}");
            closesocket(client);
            return;
        }
        ULONGLONG now = GetTickCount64();
        if (g_last_plex_ms != 0 && (now - g_last_plex_ms) < COOLDOWN_MS) {
            send_http_json(client, 202, "Accepted", "{\"ok\":true,\"action\":\"restart-plex\",\"cooldown\":true}");
            closesocket(client);
            return;
        }
        g_last_plex_ms = now;
        log_msg("INF", "POST /restart-plex requested from %s", peer_ip);

        DWORD pid = 0;
        char err_msg[256];
        if (restart_plex(&g_cfg, &pid, err_msg, sizeof(err_msg))) {
            char body[192];
            snprintf(body, sizeof(body),
                     "{\"ok\":true,\"action\":\"restart-plex\",\"plex_running\":true,\"pid\":%lu}",
                     (unsigned long)pid);
            send_http_json(client, 200, "OK", body);
        } else {
            char esc[512];
            json_escape(err_msg, esc, sizeof(esc));
            char body[640];
            snprintf(body, sizeof(body),
                     "{\"ok\":false,\"action\":\"restart-plex\",\"error\":\"%s\"}", esc);
            send_http_json(client, 500, "Internal Server Error", body);
        }
        closesocket(client);
        return;
    }

    send_http_json(client, 404, "Not Found", "{\"ok\":false,\"error\":\"not_found\"}");
    closesocket(client);
}

/* --------------------------------------------------------------------------
 * Main server loop
 * -------------------------------------------------------------------------- */

static int run_server(void) {
    if (!load_config(&g_cfg)) {
        return 1;
    }

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        log_msg("ERR", "WSAStartup failed");
        return 1;
    }

    SOCKET listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listen_sock == INVALID_SOCKET) {
        log_msg("ERR", "socket() failed (err=%d)", WSAGetLastError());
        WSACleanup();
        return 1;
    }

    BOOL opt = TRUE;
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(g_cfg.port);
    if (inet_pton(AF_INET, g_cfg.bind_ip, &addr.sin_addr) != 1) {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    }

    if (bind(listen_sock, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR) {
        log_msg("ERR", "bind(%s:%u) failed (err=%d)", g_cfg.bind_ip, (unsigned)g_cfg.port, WSAGetLastError());
        closesocket(listen_sock);
        WSACleanup();
        return 1;
    }

    if (listen(listen_sock, 8) == SOCKET_ERROR) {
        log_msg("ERR", "listen() failed (err=%d)", WSAGetLastError());
        closesocket(listen_sock);
        WSACleanup();
        return 1;
    }

    memset(&g_cpu, 0, sizeof(g_cpu));
    update_cpu_sample(&g_cpu);
    ULONGLONG last_cpu_ms = GetTickCount64();

    log_msg("INF", "MC HA Agent listening on %s:%u (allowed_ip=%s)",
            g_cfg.bind_ip, (unsigned)g_cfg.port,
            g_cfg.allowed_ip[0] ? g_cfg.allowed_ip : "*");

    while (WaitForSingleObject(g_stop_event, 0) != WAIT_OBJECT_0) {
        ULONGLONG now_ms = GetTickCount64();
        if (now_ms - last_cpu_ms >= 5000ULL) {
            update_cpu_sample(&g_cpu);
            last_cpu_ms = now_ms;
        }

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listen_sock, &rfds);

        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 250000; /* 250ms */

        int ready = select(0, &rfds, NULL, NULL, &tv);
        if (ready > 0 && FD_ISSET(listen_sock, &rfds)) {
            struct sockaddr_in peer;
            int peer_len = (int)sizeof(peer);
            SOCKET client = accept(listen_sock, (struct sockaddr *)&peer, &peer_len);
            if (client != INVALID_SOCKET) {
                char peer_ip[64] = {0};
                inet_ntop(AF_INET, &peer.sin_addr, peer_ip, sizeof(peer_ip));
                handle_client(client, peer_ip);
            }
        }
    }

    log_msg("INF", "MC HA Agent shutting down");
    closesocket(listen_sock);
    WSACleanup();
    return 0;
}

/* --------------------------------------------------------------------------
 * Windows Service plumbing
 * -------------------------------------------------------------------------- */

static void report_service_status(DWORD state, DWORD win32_exit, DWORD wait_hint) {
    static DWORD checkpoint = 1;
    g_svc_status.dwCurrentState = state;
    g_svc_status.dwWin32ExitCode = win32_exit;
    g_svc_status.dwWaitHint = wait_hint;

    if (state == SERVICE_START_PENDING) {
        g_svc_status.dwControlsAccepted = 0;
    } else {
        g_svc_status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    }

    if (state == SERVICE_RUNNING || state == SERVICE_STOPPED) {
        g_svc_status.dwCheckPoint = 0;
    } else {
        g_svc_status.dwCheckPoint = checkpoint++;
    }

    if (g_svc_handle) {
        SetServiceStatus(g_svc_handle, &g_svc_status);
    }
}

static void WINAPI service_ctrl_handler(DWORD ctrl) {
    if (ctrl == SERVICE_CONTROL_STOP || ctrl == SERVICE_CONTROL_SHUTDOWN) {
        report_service_status(SERVICE_STOP_PENDING, NO_ERROR, 3000);
        if (g_stop_event) {
            SetEvent(g_stop_event);
        }
    }
}

static void WINAPI service_main(DWORD argc, LPWSTR *argv) {
    (void)argc;
    (void)argv;

    g_svc_handle = RegisterServiceCtrlHandlerW(SERVICE_NAME, service_ctrl_handler);
    if (!g_svc_handle) {
        return;
    }

    memset(&g_svc_status, 0, sizeof(g_svc_status));
    g_svc_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_svc_status.dwServiceSpecificExitCode = 0;

    report_service_status(SERVICE_START_PENDING, NO_ERROR, 3000);

    g_stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_stop_event) {
        report_service_status(SERVICE_STOPPED, GetLastError(), 0);
        return;
    }

    report_service_status(SERVICE_RUNNING, NO_ERROR, 0);
    int rc = run_server();

    CloseHandle(g_stop_event);
    g_stop_event = NULL;
    report_service_status(SERVICE_STOPPED, (rc == 0) ? NO_ERROR : ERROR_SERVICE_SPECIFIC_ERROR, 0);
}

static BOOL WINAPI console_ctrl_handler(DWORD ctrl) {
    if (ctrl == CTRL_C_EVENT || ctrl == CTRL_BREAK_EVENT || ctrl == CTRL_CLOSE_EVENT) {
        if (g_stop_event) {
            SetEvent(g_stop_event);
        }
        return TRUE;
    }
    return FALSE;
}

static int install_service(void) {
    wchar_t exe_path[MAX_PATH];
    if (GetModuleFileNameW(NULL, exe_path, MAX_PATH) == 0) {
        fprintf(stderr, "GetModuleFileNameW failed (err=%lu)\n", (unsigned long)GetLastError());
        return 1;
    }

    wchar_t bin_path[MAX_PATH + 4];
    _snwprintf(bin_path, sizeof(bin_path) / sizeof(wchar_t), L"\"%s\"", exe_path);

    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (!scm) {
        fprintf(stderr, "OpenSCManagerW failed (err=%lu). Run as Administrator.\n", (unsigned long)GetLastError());
        return 1;
    }

    SC_HANDLE svc = CreateServiceW(
        scm,
        SERVICE_NAME,
        SERVICE_DISPLAY,
        SERVICE_ALL_ACCESS,
        SERVICE_WIN32_OWN_PROCESS,
        SERVICE_AUTO_START,
        SERVICE_ERROR_NORMAL,
        bin_path,
        NULL,
        NULL,
        NULL,
        NULL, /* LocalSystem */
        NULL
    );

    if (!svc) {
        DWORD e = GetLastError();
        if (e == ERROR_SERVICE_EXISTS) {
            printf("Service already exists; updating configuration.\n");
            svc = OpenServiceW(scm, SERVICE_NAME, SERVICE_ALL_ACCESS);
            if (svc) {
                ChangeServiceConfigW(
                    svc,
                    SERVICE_WIN32_OWN_PROCESS,
                    SERVICE_AUTO_START,
                    SERVICE_ERROR_NORMAL,
                    bin_path,
                    NULL, NULL, NULL, NULL, NULL,
                    SERVICE_DISPLAY
                );
            }
        } else {
            fprintf(stderr, "CreateServiceW failed (err=%lu)\n", (unsigned long)e);
            CloseServiceHandle(scm);
            return 1;
        }
    }

    if (svc) {
        SERVICE_DESCRIPTIONW desc;
        desc.lpDescription = SERVICE_DESC;
        ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);

        SC_ACTION actions[3];
        actions[0].Type = SC_ACTION_RESTART;
        actions[0].Delay = 5000;
        actions[1].Type = SC_ACTION_RESTART;
        actions[1].Delay = 15000;
        actions[2].Type = SC_ACTION_RESTART;
        actions[2].Delay = 60000;

        SERVICE_FAILURE_ACTIONSW fa;
        memset(&fa, 0, sizeof(fa));
        fa.dwResetPeriod = 86400;
        fa.cActions = 3;
        fa.lpsaActions = actions;
        ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);

        CloseServiceHandle(svc);
        printf("Service MCHAAgent installed successfully.\n");
    }

    CloseServiceHandle(scm);
    return 0;
}

static int uninstall_service(void) {
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) {
        fprintf(stderr, "OpenSCManagerW failed (err=%lu). Run as Administrator.\n", (unsigned long)GetLastError());
        return 1;
    }

    SC_HANDLE svc = OpenServiceW(scm, SERVICE_NAME, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
    if (!svc) {
        DWORD e = GetLastError();
        CloseServiceHandle(scm);
        if (e == ERROR_SERVICE_DOES_NOT_EXIST) {
            printf("Service MCHAAgent is not installed.\n");
            return 0;
        }
        fprintf(stderr, "OpenServiceW failed (err=%lu)\n", (unsigned long)e);
        return 1;
    }

    SERVICE_STATUS ss;
    if (ControlService(svc, SERVICE_CONTROL_STOP, &ss)) {
        for (int i = 0; i < 20; i++) {
            Sleep(250);
            if (!QueryServiceStatus(svc, &ss) || ss.dwCurrentState == SERVICE_STOPPED) {
                break;
            }
        }
    }

    int rc = 0;
    if (!DeleteService(svc)) {
        fprintf(stderr, "DeleteService failed (err=%lu)\n", (unsigned long)GetLastError());
        rc = 1;
    } else {
        printf("Service MCHAAgent uninstalled successfully.\n");
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return rc;
}

int wmain(int argc, wchar_t **argv) {
    InitializeCriticalSection(&g_log_lock);
    g_log_lock_ready = true;

    int rc = 0;
    if (argc >= 2) {
        if (_wcsicmp(argv[1], L"--install") == 0) {
            rc = install_service();
        } else if (_wcsicmp(argv[1], L"--uninstall") == 0) {
            rc = uninstall_service();
        } else if (_wcsicmp(argv[1], L"--console") == 0) {
            g_console_mode = true;
            g_stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
            SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
            rc = run_server();
            if (g_stop_event) {
                CloseHandle(g_stop_event);
            }
        } else {
            fprintf(stderr, "Usage: mc-ha-agent.exe [--install | --uninstall | --console]\n");
            rc = 2;
        }
    } else {
        SERVICE_TABLE_ENTRYW table[] = {
            { SERVICE_NAME, service_main },
            { NULL, NULL }
        };
        if (!StartServiceCtrlDispatcherW(table)) {
            DWORD e = GetLastError();
            if (e == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
                fprintf(stderr, "Run as a Windows Service, or pass --console / --install / --uninstall.\n");
            }
            rc = 1;
        }
    }

    DeleteCriticalSection(&g_log_lock);
    g_log_lock_ready = false;
    return rc;
}
