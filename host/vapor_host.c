// Windows services that Blood's standard library does not cover yet.
//
// Everything here is a thin, bounded wrapper: HTTPS through WinHTTP (system TLS), DPAPI,
// the registry, launching, the clipboard, icons, the tray, the bundled fonts, and the loopback
// listener that receives the Steam sign-in redirect. Application logic lives in the .blood files.
//
// Threading: Blood calls every function from the UI thread. HTTP requests and the sign-in
// listener run on worker threads and hand results back through locked queues that the UI polls.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <dpapi.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <shellapi.h>
#include <commdlg.h>
#include <tlhelp32.h>
#include <appmodel.h>
#include <winhttp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_RESPONSE_BYTES (16u * 1024u * 1024u)
#define MAX_TEXT_BYTES     (64u * 1024u)
#define HTTP_THREADS       6

static HWND g_main;

// ---------------------------------------------------------------------------------- text

// UTF-8 to a NUL-terminated heap UTF-16 string. NULL for empty, oversized, invalid or
// NUL-containing input, so no caller can be handed a silently truncated string.
static wchar_t *widen(const uint8_t *s, size_t n) {
    if (!s || n == 0 || n > MAX_TEXT_BYTES || memchr(s, 0, n)) return NULL;
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)n, NULL, 0);
    if (need <= 0) return NULL;
    wchar_t *w = malloc(((size_t)need + 1) * sizeof(wchar_t));
    if (!w) return NULL;
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)n, w, need);
    w[need] = 0;
    return w;
}

static bool has_prefix(const wchar_t *s, const wchar_t *prefix) {
    return _wcsnicmp(s, prefix, wcslen(prefix)) == 0;
}

// ---------------------------------------------------------------------------------- https

typedef struct Request {
    uint64_t        id;
    wchar_t        *url;
    uint8_t        *body;
    size_t          body_len;
    uint8_t        *out;
    size_t          out_len;
    uint32_t        status; // 0 when the request never got an HTTP response
    HINTERNET       session;
    struct Request *next;
} Request;

static SRWLOCK             g_done_lock = SRWLOCK_INIT;
static Request            *g_done;
static HINTERNET           g_session;
static HINTERNET           g_direct; // for a private server
static PTP_POOL            g_pool;
static TP_CALLBACK_ENVIRON g_pool_env;

static void request_free(Request *r) {
    if (!r) return;
    if (r->body) SecureZeroMemory(r->body, r->body_len);
    if (r->url) SecureZeroMemory(r->url, wcslen(r->url) * sizeof(wchar_t)); // may hold an API key or a private address
    free(r->url);
    free(r->body);
    free(r->out);
    free(r);
}

static bool http_ready(void) {
    if (g_session && g_pool) return true;
    if (!g_session) {
        g_session = WinHttpOpen(L"GameLibrary/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!g_session) return false;
        WinHttpSetTimeouts(g_session, 8000, 8000, 15000, 20000);
        DWORD gzip = WINHTTP_DECOMPRESSION_FLAG_ALL;
        WinHttpSetOption(g_session, WINHTTP_OPTION_DECOMPRESSION, &gzip, sizeof gzip);
    }
    if (!g_pool) {
        g_pool = CreateThreadpool(NULL);
        if (!g_pool) return false;
        SetThreadpoolThreadMaximum(g_pool, HTTP_THREADS);
        InitializeThreadpoolEnvironment(&g_pool_env);
        SetThreadpoolCallbackPool(&g_pool_env, g_pool);
    }
    return true;
}

static void http_perform(Request *r) {
    wchar_t        host[256];
    URL_COMPONENTS u = { .dwStructSize = sizeof u, .lpszHostName = host, .dwHostNameLength = 256,
                         .dwUrlPathLength = (DWORD)-1, .dwExtraInfoLength = (DWORD)-1 };
    if (!WinHttpCrackUrl(r->url, 0, 0, &u) || u.nScheme != INTERNET_SCHEME_HTTPS) return;

    HINTERNET conn = WinHttpConnect(r->session, host, u.nPort, 0);
    if (!conn) return;
    // lpszUrlPath points into r->url and runs through the query string.
    HINTERNET req = WinHttpOpenRequest(conn, r->body ? L"POST" : L"GET",
                                       u.dwUrlPathLength + u.dwExtraInfoLength ? u.lpszUrlPath : L"/",
                                       NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       WINHTTP_FLAG_SECURE);
    if (req) {
        const wchar_t *head = r->body ? L"Content-Type: application/x-www-form-urlencoded\r\n"
                                      : WINHTTP_NO_ADDITIONAL_HEADERS;
        if (WinHttpSendRequest(req, head, r->body ? (DWORD)-1 : 0, r->body, (DWORD)r->body_len,
                               (DWORD)r->body_len, 0) &&
            WinHttpReceiveResponse(req, NULL)) {
            DWORD status = 0, size = sizeof status;
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
            size_t cap = 0;
            bool   ok = true;
            for (;;) {
                if (cap - r->out_len < 32768) {
                    size_t   grown = cap ? cap * 2 : 65536;
                    uint8_t *p = grown <= MAX_RESPONSE_BYTES * 2 ? realloc(r->out, grown) : NULL;
                    if (!p) { ok = false; break; }
                    r->out = p;
                    cap = grown;
                }
                DWORD got = 0;
                if (!WinHttpReadData(req, r->out + r->out_len, (DWORD)(cap - r->out_len), &got)) { ok = false; break; }
                if (got == 0) break;
                r->out_len += got;
                if (r->out_len > MAX_RESPONSE_BYTES) { ok = false; break; }
            }
            // A half-read body must not look like a complete one.
            if (ok) r->status = status;
            else r->out_len = 0;
        }
        WinHttpCloseHandle(req);
    }
    WinHttpCloseHandle(conn);
}

static void CALLBACK http_worker(PTP_CALLBACK_INSTANCE inst, void *ctx) {
    (void)inst;
    Request *r = ctx;
    http_perform(r);
    AcquireSRWLockExclusive(&g_done_lock);
    r->next = g_done;
    g_done = r;
    ReleaseSRWLockExclusive(&g_done_lock);
}

static DWORD WINAPI direct_worker(void *ctx) {
    http_worker(NULL, ctx);
    return 0;
}

// Starts a GET to a private server. It gives up sooner than other requests, never goes through a
// proxy and never follows a redirect. It has a thread of its own, so that it doesn't wait behind
// artwork. Its reply comes with the others. Returns 1 if it started.
int32_t vapor_http_direct(uint64_t id, const uint8_t *url, size_t url_len) {
    if (!g_direct) {
        DWORD     never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        HINTERNET net = WinHttpOpen(L"GameLibrary/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!net) return 0;
        if (!WinHttpSetTimeouts(net, 4000, 4000, 4000, 4000) || !WinHttpSetOption(net, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof never)) {
            WinHttpCloseHandle(net);
            return 0;
        }
        g_direct = net;
    }
    Request *r = calloc(1, sizeof *r);
    if (!r) return 0;
    r->id = id;
    r->session = g_direct;
    r->url = widen(url, url_len);
    HANDLE t = r->url ? CreateThread(NULL, 0, direct_worker, r, 0, NULL) : NULL;
    if (!t) { request_free(r); return 0; }
    CloseHandle(t);
    return 1;
}

// Starts a GET, or a form POST when `body` is non-empty. Returns 1 if it was queued.
int32_t vapor_http_start(uint64_t id, const uint8_t *url, size_t url_len, const uint8_t *body, size_t body_len) {
    if (!http_ready() || body_len > MAX_TEXT_BYTES) return 0;
    Request *r = calloc(1, sizeof *r);
    if (!r) return 0;
    r->id = id;
    r->session = g_session;
    r->url = widen(url, url_len);
    if (body_len) {
        r->body = malloc(body_len);
        if (r->body) memcpy(r->body, body, body_len);
        r->body_len = body_len;
    }
    if (!r->url || (body_len && !r->body) || !TrySubmitThreadpoolCallback(http_worker, r, &g_pool_env)) {
        if (!r->body) r->body_len = 0;
        request_free(r);
        return 0;
    }
    return 1;
}

// Reports one finished request without consuming it. Returns 0 when none is waiting.
int32_t vapor_http_next(uint64_t *id, uint32_t *status, uint64_t *len) {
    AcquireSRWLockShared(&g_done_lock);
    Request *r = g_done;
    if (r) { *id = r->id; *status = r->status; *len = r->out_len; }
    ReleaseSRWLockShared(&g_done_lock);
    return r != NULL;
}

// Copies out and releases the finished request `id`. Returns the bytes copied.
uint64_t vapor_http_take(uint64_t id, uint8_t *out, size_t cap) {
    AcquireSRWLockExclusive(&g_done_lock);
    Request **at = &g_done;
    while (*at && (*at)->id != id) at = &(*at)->next;
    Request *r = *at;
    if (r) *at = r->next;
    ReleaseSRWLockExclusive(&g_done_lock);
    if (!r) return 0;
    uint64_t n = r->out_len <= cap ? r->out_len : 0;
    if (n) memcpy(out, r->out, n);
    request_free(r);
    return n;
}

// ---------------------------------------------------------------------------- sign-in listener

static SRWLOCK g_auth_lock = SRWLOCK_INIT;
static char    g_auth_target[16384];
static size_t  g_auth_len;
static LONG    g_auth_epoch; // bumping it retires the running listener thread

typedef struct Listener { SOCKET sock; LONG epoch; } Listener;

static const char AUTH_PAGE[] =
    "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\n"
    "Referrer-Policy: no-referrer\r\nConnection: close\r\n\r\n"
    "<!doctype html><meta charset=utf-8><title>Vapor</title>"
    "<body style=\"margin:0;height:100vh;display:grid;place-content:center;text-align:center;"
    "background:#06090d;color:#e8f1f5;font:16px 'Segoe UI',sans-serif\">"
    "<h1 style=\"font-weight:600;margin:0 0 8px\">Back to Vapor</h1>"
    "<p style=\"margin:0;color:#8fa3ad\">Steam has replied. You can close this tab.</p>";
static const char AUTH_404[] = "HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";

static void auth_serve(SOCKET c) {
    DWORD wait_ms = 3000;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&wait_ms, sizeof wait_ms);
    char   buf[16384];
    size_t n = 0;
    while (n < sizeof buf - 1) {
        int got = recv(c, buf + n, (int)(sizeof buf - 1 - n), 0);
        if (got <= 0) break;
        n += (size_t)got;
        buf[n] = 0;
        if (strstr(buf, "\r\n\r\n")) break;
    }
    buf[n] = 0;
    char *end = strncmp(buf, "GET /auth/", 10) == 0 ? strchr(buf + 4, ' ') : NULL;
    if (end) {
        size_t len = (size_t)(end - (buf + 4));
        AcquireSRWLockExclusive(&g_auth_lock);
        memcpy(g_auth_target, buf + 4, len);
        g_auth_len = len;
        ReleaseSRWLockExclusive(&g_auth_lock);
        send(c, AUTH_PAGE, (int)sizeof AUTH_PAGE - 1, 0);
    } else {
        send(c, AUTH_404, (int)sizeof AUTH_404 - 1, 0);
    }
    shutdown(c, SD_SEND);
    closesocket(c);
}

static DWORD WINAPI auth_thread(void *ctx) {
    Listener *l = ctx;
    ULONGLONG stop_at = GetTickCount64() + 10u * 60u * 1000u;
    while (InterlockedCompareExchange(&g_auth_epoch, 0, 0) == l->epoch && GetTickCount64() < stop_at) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(l->sock, &set);
        struct timeval tv = { 0, 200000 };
        if (select(0, &set, NULL, NULL, &tv) > 0) {
            SOCKET c = accept(l->sock, NULL, NULL);
            if (c != INVALID_SOCKET) auth_serve(c);
        }
    }
    closesocket(l->sock);
    free(l);
    return 0;
}

// Listens on a free 127.0.0.1 port for the sign-in redirect. Returns the port, or 0.
uint32_t vapor_auth_listen(void) {
    static bool started;
    WSADATA     wsa;
    if (!started && WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 0;
    started = true;
    LONG epoch = InterlockedIncrement(&g_auth_epoch);
    AcquireSRWLockExclusive(&g_auth_lock);
    g_auth_len = 0;
    ReleaseSRWLockExclusive(&g_auth_lock);

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return 0;
    BOOL only = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&only, sizeof only);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int                n = sizeof a;
    Listener          *l = malloc(sizeof *l);
    if (!l || bind(s, (struct sockaddr *)&a, n) || listen(s, 4) || getsockname(s, (struct sockaddr *)&a, &n)) {
        free(l);
        closesocket(s);
        return 0;
    }
    *l = (Listener){ s, epoch };
    HANDLE t = CreateThread(NULL, 0, auth_thread, l, 0, NULL);
    if (!t) { free(l); closesocket(s); return 0; }
    CloseHandle(t);
    return ntohs(a.sin_port);
}

// Takes the request target the browser was redirected to, such as "/auth/<nonce>?openid...".
uint64_t vapor_auth_poll(uint8_t *out, size_t cap) {
    AcquireSRWLockExclusive(&g_auth_lock);
    size_t n = g_auth_len <= cap ? g_auth_len : 0;
    memcpy(out, g_auth_target, n);
    g_auth_len = 0;
    ReleaseSRWLockExclusive(&g_auth_lock);
    return n;
}

void vapor_auth_stop(void) { InterlockedIncrement(&g_auth_epoch); }

// ------------------------------------------------------------------------------ registry, secrets

// Reads a REG_SZ. `root` 0 is HKEY_CURRENT_USER, 1 is 32-bit HKEY_LOCAL_MACHINE.
uint64_t vapor_reg_read(uint32_t root, const uint8_t *key, size_t key_len, const uint8_t *name, size_t name_len,
                        uint8_t *out, size_t cap) {
    wchar_t *k = widen(key, key_len), *v = widen(name, name_len);
    wchar_t  data[1024];
    DWORD    size = sizeof data;
    uint64_t n = 0;
    if (k && v &&
        RegGetValueW(root ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER, k, v,
                     RRF_RT_REG_SZ | (root ? RRF_SUBKEY_WOW6432KEY : 0), NULL, data, &size) == ERROR_SUCCESS) {
        int got = WideCharToMultiByte(CP_UTF8, 0, data, -1, (char *)out, (int)(cap < INT32_MAX ? cap : INT32_MAX), NULL, NULL);
        if (got > 1) n = (uint64_t)got - 1; // without the terminator
    }
    free(k);
    free(v);
    return n;
}

static uint64_t dpapi(bool seal, const uint8_t *in, size_t len, uint8_t *out, size_t cap) {
    if (!in || len == 0 || len > MAX_TEXT_BYTES) return 0;
    DATA_BLOB src = { (DWORD)len, (BYTE *)in }, dst = { 0 };
    BOOL ok = seal ? CryptProtectData(&src, L"Vapor", NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &dst)
                   : CryptUnprotectData(&src, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &dst);
    if (!ok) return 0;
    uint64_t n = dst.cbData <= cap ? dst.cbData : 0;
    if (n) memcpy(out, dst.pbData, n);
    SecureZeroMemory(dst.pbData, dst.cbData);
    LocalFree(dst.pbData);
    return n;
}

// Encrypts for the current Windows user only.
uint64_t vapor_seal(const uint8_t *in, size_t len, uint8_t *out, size_t cap) { return dpapi(true, in, len, out, cap); }
uint64_t vapor_unseal(const uint8_t *in, size_t len, uint8_t *out, size_t cap) { return dpapi(false, in, len, out, cap); }

// -------------------------------------------------------------------------------------- shell

// Opens a link. Only web pages and the launchers' own protocols are allowed, because some
// links are built from files and web responses that Vapor does not control.
int32_t vapor_open_uri(const uint8_t *uri, size_t len) {
    wchar_t *w = widen(uri, len);
    int32_t  ok = 0;
    if (w && (has_prefix(w, L"https://") || has_prefix(w, L"steam://") || has_prefix(w, L"com.epicgames.launcher://") ||
              has_prefix(w, L"origin2://game/launch?") || wcscmp(w, L"ms-settings:appsfeatures") == 0))
        ok = (INT_PTR)ShellExecuteW(NULL, L"open", w, NULL, NULL, SW_SHOWNORMAL) > 32;
    free(w);
    return ok;
}

// Shows a folder in File Explorer.
int32_t vapor_open_folder(const uint8_t *dir, size_t len) {
    wchar_t *w = widen(dir, len);
    int32_t  ok = 0;
    if (w && wcslen(w) > 3 && w[1] == L':') {
        for (wchar_t *c = w; *c; c++) if (*c == L'/') *c = L'\\';
        DWORD attr = GetFileAttributesW(w);
        // "explore" only ever opens a folder, so a program's path can't be run by mistake.
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
            ok = (INT_PTR)ShellExecuteW(NULL, L"explore", w, NULL, NULL, SW_SHOWNORMAL) > 32;
    }
    free(w);
    return ok;
}

// Shows a local file selected in File Explorer.
int32_t vapor_reveal_file(const uint8_t *path, size_t len) {
    wchar_t *w = widen(path, len);
    int32_t  ok = 0;
    if (w && wcslen(w) > 3 && wcslen(w) < MAX_PATH && w[1] == L':') {
        for (wchar_t *c = w; *c; c++) if (*c == L'/') *c = L'\\';
        DWORD attr = GetFileAttributesW(w);
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            wchar_t arg[MAX_PATH + 16];
            swprintf_s(arg, MAX_PATH + 16, L"/select,\"%s\"", w);
            ok = (INT_PTR)ShellExecuteW(NULL, L"open", L"explorer.exe", arg, NULL, SW_SHOWNORMAL) > 32;
        }
    }
    free(w);
    return ok;
}

// Opens a Windows file picker. `kind` 0 = .exe program, 1 = image file.
// Writes the chosen UTF-8 path with forward slashes, or returns 0 if cancelled.
uint64_t vapor_pick_file(uint32_t kind, uint8_t *out, size_t cap) {
    wchar_t file[MAX_PATH] = L"";
    OPENFILENAMEW ofn = {
        .lStructSize = sizeof ofn,
        .hwndOwner = g_main,
        .lpstrFilter = kind == 0 ? L"Programs (*.exe)\0*.exe\0All files (*.*)\0*.*\0"
                                 : L"Images (*.png;*.jpg;*.jpeg;*.webp)\0*.png;*.jpg;*.jpeg;*.webp\0All files (*.*)\0*.*\0",
        .lpstrFile = file,
        .nMaxFile = MAX_PATH,
        .Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR,
    };
    if (!GetOpenFileNameW(&ofn)) return 0;
    for (wchar_t *c = file; *c; c++) if (*c == L'\\') *c = L'/';
    int got = WideCharToMultiByte(CP_UTF8, 0, file, -1, (char *)out, (int)(cap < INT32_MAX ? cap : INT32_MAX), NULL, NULL);
    return got > 1 ? (uint64_t)got - 1 : 0;
}

// Drive `ix`, counting from A. Writes its letter, a colon and its name, such as "C:Windows".
// Returns the bytes written, or 0 when there is no such drive in this PC or it has no disk in it.
uint64_t vapor_disk(uint32_t ix, uint8_t *out, size_t cap, uint64_t *free_bytes, uint64_t *total) {
    if (ix > 25 || !(GetLogicalDrives() >> ix & 1)) return 0;
    wchar_t root[] = { (wchar_t)(L'A' + ix), L':', L'\\', 0 }, text[MAX_PATH + 4];
    UINT    kind = GetDriveTypeW(root);
    if (kind != DRIVE_FIXED && kind != DRIVE_REMOVABLE) return 0; // not network drives or discs
    DWORD          old = 0;
    ULARGE_INTEGER room, all;
    wchar_t        name[MAX_PATH + 1] = L"";
    SetThreadErrorMode(SEM_FAILCRITICALERRORS, &old); // an empty card reader would ask for a disk
    BOOL ok = GetDiskFreeSpaceExW(root, &room, &all, NULL);
    if (ok) GetVolumeInformationW(root, name, MAX_PATH + 1, NULL, NULL, NULL, NULL, 0);
    SetThreadErrorMode(old, NULL);
    if (!ok) return 0;
    *free_bytes = room.QuadPart;
    *total = all.QuadPart;
    swprintf_s(text, MAX_PATH + 4, L"%c:%s", root[0], name);
    int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, (char *)out, (int)cap, NULL, NULL);
    return n > 1 ? (uint64_t)n - 1 : 0;
}

// Minutes to add to UTC for this PC's local time.
int32_t vapor_utc_offset(void) {
    TIME_ZONE_INFORMATION z;
    DWORD                 kind = GetTimeZoneInformation(&z);
    LONG                  bias = z.Bias + (kind == TIME_ZONE_ID_DAYLIGHT ? z.DaylightBias : kind == TIME_ZONE_ID_STANDARD ? z.StandardBias : 0);
    return (int32_t)-bias;
}

// The two-letter country set in Windows, such as "US". Returns the bytes written, 0 if unknown.
uint64_t vapor_country(uint8_t *out, size_t cap) {
    wchar_t geo[8];
    if (cap < 2 || GetUserDefaultGeoName(geo, 8) != 3) return 0; // regions such as "001" are longer
    for (int i = 0; i < 2; i++) {
        if (geo[i] < L'A' || geo[i] > L'Z') return 0;
        out[i] = (uint8_t)geo[i];
    }
    return 2;
}

// Whether `path` is the full local path of an .exe that is there. Fixes its slashes and writes the
// folder it is in.
static bool program_there(wchar_t *path, wchar_t dir[MAX_PATH]) {
    size_t n = path ? wcslen(path) : 0;
    if (n <= 7 || n >= MAX_PATH || path[1] != L':' || _wcsicmp(path + n - 4, L".exe") != 0) return false;
    for (wchar_t *c = path; *c; c++) if (*c == L'/') *c = L'\\';
    DWORD attr = GetFileAttributesW(path);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) return false;
    wcscpy_s(dir, MAX_PATH, path);
    wchar_t *cut = wcsrchr(dir, L'\\');
    if (cut) *cut = 0;
    return true;
}

// Starts an installed .exe, given by its full local path, in its own folder.
int32_t vapor_run(const uint8_t *exe, size_t exe_len, const uint8_t *args, size_t args_len) {
    wchar_t *path = widen(exe, exe_len), *a = args_len ? widen(args, args_len) : NULL, dir[MAX_PATH];
    int32_t  ok = 0;
    if ((a || !args_len) && program_there(path, dir)) ok = (INT_PTR)ShellExecuteW(NULL, L"open", path, a, dir, SW_SHOWNORMAL) > 32;
    free(path);
    free(a);
    return ok;
}

// Starts an installed .exe and reports its process id when available. Returns 1 on success.
int32_t vapor_run_track(const uint8_t *exe, size_t exe_len, const uint8_t *args, size_t args_len, uint32_t *pid) {
    *pid = 0;
    wchar_t *path = widen(exe, exe_len), *a = args_len ? widen(args, args_len) : NULL, dir[MAX_PATH];
    int32_t  ok = 0;
    if ((a || !args_len) && program_there(path, dir)) {
        SHELLEXECUTEINFOW x = { .cbSize = sizeof x, .fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC,
                                .lpVerb = L"open", .lpFile = path, .lpParameters = a, .lpDirectory = dir, .nShow = SW_SHOWNORMAL };
        if (ShellExecuteExW(&x)) {
            ok = 1;
            if (x.hProcess) {
                *pid = GetProcessId(x.hProcess);
                CloseHandle(x.hProcess);
            }
        }
    }
    free(path);
    free(a);
    return ok;
}

// Returns 1 when process `pid` is still running.
int32_t vapor_pid_alive(uint32_t pid) {
    if (pid == 0) return 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!h) return 0;
    DWORD code = 0;
    bool  alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT && GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return alive ? 1 : 0;
}

// Returns 1 when any running process (other than known launchers/uninstallers) lives under `dir`.
int32_t vapor_dir_running(const uint8_t *dir, size_t len) {
    wchar_t *want = widen(dir, len);
    if (!want || wcslen(want) < 4 || want[1] != L':') { free(want); return 0; }
    for (wchar_t *c = want; *c; c++) if (*c == L'/') *c = L'\\';
    size_t n = wcslen(want);
    while (n > 3 && want[n - 1] == L'\\') want[--n] = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) { free(want); return 0; }
    PROCESSENTRY32W pe = { .dwSize = sizeof pe };
    int32_t         found = 0;
    DWORD           self = GetCurrentProcessId();
    for (BOOL more = Process32FirstW(snap, &pe); more && !found; more = Process32NextW(snap, &pe)) {
        if (pe.th32ProcessID == 0 || pe.th32ProcessID == self) continue;
        HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
        if (!hp) continue;
        wchar_t img[MAX_PATH];
        DWORD   cap = MAX_PATH;
        if (QueryFullProcessImageNameW(hp, 0, img, &cap) && _wcsnicmp(img, want, n) == 0 && (img[n] == L'\\' || img[n] == 0)) {
            const wchar_t *base = wcsrchr(img, L'\\');
            base = base ? base + 1 : img;
            if (_wcsicmp(base, L"Battle.net.exe") != 0 && _wcsicmp(base, L"RiotClientServices.exe") != 0 &&
                _wcsicmp(base, L"EpicGamesLauncher.exe") != 0 && _wcsicmp(base, L"EADesktop.exe") != 0 &&
                _wcsicmp(base, L"RSI Launcher.exe") != 0 && _wcsicmp(base, L"MinecraftLauncher.exe") != 0 &&
                _wcsnicmp(base, L"unins", 5) != 0) {
                found = 1;
            }
        }
        CloseHandle(hp);
    }
    CloseHandle(snap);
    free(want);
    return found;
}

// The installers that are running. Boys Night and the Apps page each have a slot, with the same
// numbers as in vapor_update.c.
enum { INSTALLERS = 3 };
static HANDLE g_installer[INSTALLERS];

// Starts an installer the same way, and keeps hold of it so that vapor_installer_state can tell how
// it ended. One at a time in each slot. Returns 1 if it started.
int32_t vapor_installer_start(uint32_t slot, const uint8_t *exe, size_t exe_len, const uint8_t *args, size_t args_len) {
    if (slot >= INSTALLERS || g_installer[slot]) return 0;
    wchar_t *path = widen(exe, exe_len), *a = args_len ? widen(args, args_len) : NULL, dir[MAX_PATH];
    if ((a || !args_len) && program_there(path, dir)) {
        SHELLEXECUTEINFOW x = { .cbSize = sizeof x, .fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI,
                                .lpVerb = L"open", .lpFile = path, .lpParameters = a, .lpDirectory = dir, .nShow = SW_SHOWNORMAL };
        if (ShellExecuteExW(&x)) g_installer[slot] = x.hProcess;
    }
    free(path);
    free(a);
    return g_installer[slot] != NULL;
}

// How the one in `slot` is doing: 0 no installer, 1 it is running, 2 it ended with `code`, which is said once.
int32_t vapor_installer_state(uint32_t slot, uint32_t *code) {
    *code = 0;
    if (slot >= INSTALLERS || !g_installer[slot]) return 0;
    if (WaitForSingleObject(g_installer[slot], 0) == WAIT_TIMEOUT) return 1;
    DWORD ended = 1;
    if (!GetExitCodeProcess(g_installer[slot], &ended)) ended = 1;
    CloseHandle(g_installer[slot]);
    g_installer[slot] = NULL;
    *code = ended;
    return 2;
}

// Reads a text value of a program in the list. Tabs and line breaks would break up the output.
static bool program_text(HKEY list, const wchar_t *name, const wchar_t *what, wchar_t *out, DWORD chars) {
    DWORD size = chars * sizeof(wchar_t);
    // Paths such as %ProgramFiles% are filled in.
    if (RegGetValueW(list, name, what, RRF_RT_REG_SZ, NULL, out, &size) != ERROR_SUCCESS) { *out = 0; return false; }
    for (wchar_t *c = out; *c; c++) if (*c < L' ') *c = L' ';
    return *out != 0;
}

// Writes Windows' list of installed programs, for those that say where they are: the key, the
// folder and the uninstall command, with tabs between them, one program on each line. Stops
// before a line that doesn't fit.
uint64_t vapor_programs(uint8_t *out, size_t cap) {
    static const struct { HKEY root; REGSAM view; } lists[] = {
        { HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY }, { HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY }, { HKEY_CURRENT_USER, 0 },
    };
    size_t at = 0;
    if (cap > INT32_MAX) cap = INT32_MAX;
    for (size_t l = 0; l < sizeof lists / sizeof *lists; l++) {
        HKEY list;
        if (RegOpenKeyExW(lists[l].root, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall", 0,
                          KEY_READ | lists[l].view, &list) != ERROR_SUCCESS) continue;
        wchar_t name[256];
        for (DWORD ix = 0, n = 256; RegEnumKeyExW(list, ix, name, &n, NULL, NULL, NULL, NULL) != ERROR_NO_MORE_ITEMS; ix++, n = 256) {
            wchar_t dir[1024], cmd[1024], line[2320], *from = dir;
            if (n >= 256) continue;
            program_text(list, name, L"UninstallString", cmd, 1024);
            if (!program_text(list, name, L"InstallLocation", dir, 1024)) {
                // Some leave it out, but keep their uninstaller in the same folder.
                wcscpy_s(dir, 1024, cmd);
                wchar_t *end = *dir == L'"' ? wcschr(dir + 1, L'"') : NULL;
                if (!end) continue;
                *end = 0;
                end = wcsrchr(dir, L'\\');
                if (!end) continue;
                *end = 0;
            }
            size_t len = wcslen(dir);
            if (dir[len - 1] == L'"') dir[len - 1] = 0;
            if (*from == L'"') from++;
            if (!from[0] || from[1] != L':') continue;
            swprintf_s(line, 2320, L"%s\t%s\t%s", name, from, cmd);
            int got = at < cap ? WideCharToMultiByte(CP_UTF8, 0, line, -1, (char *)out + at, (int)(cap - at), NULL, NULL) : 0;
            if (got <= 1) { RegCloseKey(list); return at; }
            at += (size_t)got;
            out[at - 1] = '\n'; // in place of the terminator
        }
        RegCloseKey(list);
    }
    return at;
}

// Looks up an installed Microsoft Store app by its package family. Writes the id Windows starts it
// by, a line break and its folder. Returns the bytes written, or 0 when it isn't installed.
uint64_t vapor_store_app(const uint8_t *family, size_t len, uint8_t *out, size_t cap) {
    wchar_t *w = widen(family, len), *names = NULL, *text = NULL;
    PWSTR   *full = NULL;
    BYTE    *ids = NULL;
    UINT32   count = 0, chars = 0, bytes = 0, apps = 0, n = MAX_PATH;
    wchar_t  dir[MAX_PATH];
    uint64_t wrote = 0;
    PACKAGE_INFO_REFERENCE info = NULL;
    if (!w || GetPackagesByPackageFamily(w, &count, NULL, &chars, NULL) != ERROR_INSUFFICIENT_BUFFER) goto done;
    full = calloc(count, sizeof *full);
    names = calloc(chars, sizeof *names);
    if (!full || !names || GetPackagesByPackageFamily(w, &count, full, &chars, names) != ERROR_SUCCESS || count == 0) goto done;
    if (GetPackagePathByFullName(full[0], &n, dir) != ERROR_SUCCESS || OpenPackageInfoByFullName(full[0], 0, &info) != ERROR_SUCCESS) goto done;
    if (GetPackageApplicationIds(info, &bytes, NULL, &apps) != ERROR_INSUFFICIENT_BUFFER) goto done;
    ids = malloc(bytes);
    if (!ids || GetPackageApplicationIds(info, &bytes, ids, &apps) != ERROR_SUCCESS || apps == 0) goto done;
    PCWSTR id = *(PCWSTR *)ids;
    size_t need = wcslen(id) + wcslen(dir) + 2;
    text = malloc(need * sizeof *text);
    if (!text) goto done;
    swprintf_s(text, need, L"%s\n%s", id, dir);
    int got = WideCharToMultiByte(CP_UTF8, 0, text, -1, (char *)out, (int)(cap < INT32_MAX ? cap : INT32_MAX), NULL, NULL);
    if (got > 1) wrote = (uint64_t)got - 1;
done:
    if (info) ClosePackageInfo(info);
    free(text);
    free(ids);
    free(names);
    free(full);
    free(w);
    return wrote;
}

// Starts a Microsoft Store app by its id, `Package_publisher!App`, as the Start menu does.
int32_t vapor_start_app(const uint8_t *id, size_t len) {
    wchar_t *w = widen(id, len), link[256];
    int32_t  ok = 0;
    if (w && wcslen(w) < 200 && wcschr(w, L'!') &&
        wcsspn(w, L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-!") == wcslen(w)) {
        swprintf_s(link, 256, L"shell:AppsFolder\\%s", w);
        ok = (INT_PTR)ShellExecuteW(NULL, L"open", link, NULL, NULL, SW_SHOWNORMAL) > 32;
    }
    free(w);
    return ok;
}

int32_t vapor_clipboard(const uint8_t *text, size_t len) {
    wchar_t *w = widen(text, len);
    if (!w) return 0;
    size_t  bytes = (wcslen(w) + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    int32_t ok = 0;
    if (mem) {
        void *p = GlobalLock(mem);
        if (p) { memcpy(p, w, bytes); GlobalUnlock(mem); }
        if (p && OpenClipboard(NULL)) {
            EmptyClipboard();
            ok = SetClipboardData(CF_UNICODETEXT, mem) != NULL;
            CloseClipboard();
        }
        if (!ok) GlobalFree(mem); // on success the clipboard owns it
    }
    free(w);
    return ok;
}

// Copies straight RGBA pixels (w x h) to the clipboard as a bottom-up 32-bit DIB. Returns 1 on success.
int32_t vapor_clipboard_image(uint32_t w, uint32_t h, const uint8_t *rgba, size_t len) {
    if (w == 0 || h == 0 || w > 8192 || h > 8192) return 0;
    size_t pixels = (size_t)w * (size_t)h * 4u;
    if (!rgba || len < pixels) return 0;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + pixels);
    if (!mem) return 0;
    uint8_t *p = GlobalLock(mem);
    int32_t  ok = 0;
    if (p) {
        BITMAPINFOHEADER hdr = { .biSize = sizeof hdr, .biWidth = (LONG)w, .biHeight = (LONG)h, .biPlanes = 1,
                                 .biBitCount = 32, .biCompression = BI_RGB, .biSizeImage = (DWORD)pixels };
        memcpy(p, &hdr, sizeof hdr);
        uint8_t *dst = p + sizeof hdr;
        size_t   row = (size_t)w * 4u;
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *src_row = rgba + (size_t)(h - 1u - y) * row;
            uint8_t       *dst_row = dst + (size_t)y * row;
            for (uint32_t x = 0; x < w; x++) {
                dst_row[x * 4 + 0] = src_row[x * 4 + 2];
                dst_row[x * 4 + 1] = src_row[x * 4 + 1];
                dst_row[x * 4 + 2] = src_row[x * 4 + 0];
                dst_row[x * 4 + 3] = 255;
            }
        }
        GlobalUnlock(mem);
        if (OpenClipboard(NULL)) {
            EmptyClipboard();
            ok = SetClipboardData(CF_DIB, mem) != NULL;
            CloseClipboard();
        }
    }
    if (!ok) GlobalFree(mem);
    return ok;
}

// ---------------------------------------------------------------------------------------- icons

// Writes the first icon in an .exe or .ico as size x size straight RGBA. Returns 1 on success.
int32_t vapor_icon(const uint8_t *path, size_t path_len, uint32_t size, uint8_t *out, size_t cap) {
    if (size == 0 || size > 256 || cap < (size_t)size * size * 4) return 0;
    wchar_t *w = widen(path, path_len);
    HICON    icon = NULL;
    UINT     id = 0;
    int32_t  ok = 0;
    if (w && wcslen(w) < MAX_PATH) {
        for (wchar_t *c = w; *c; c++) if (*c == L'/') *c = L'\\';
        if (PrivateExtractIconsW(w, 0, (int)size, (int)size, &icon, &id, 1, 0) != 1) icon = NULL;
    }
    free(w);
    if (!icon) return 0;
    ICONINFO info;
    if (GetIconInfo(icon, &info)) {
        BITMAPINFO bi = { .bmiHeader = { .biSize = sizeof(BITMAPINFOHEADER), .biWidth = (LONG)size,
                                         .biHeight = -(LONG)size, .biPlanes = 1, .biBitCount = 32 } };
        HDC dc = GetDC(NULL);
        if (info.hbmColor && GetDIBits(dc, info.hbmColor, 0, size, out, &bi, DIB_RGB_COLORS) == (int)size) {
            bool   any_alpha = false;
            size_t n = (size_t)size * size;
            for (size_t i = 0; i < n; i++) any_alpha |= out[i * 4 + 3] != 0;
            for (size_t i = 0; i < n; i++) {
                uint8_t b = out[i * 4];
                out[i * 4] = out[i * 4 + 2];
                out[i * 4 + 2] = b;
                if (!any_alpha) out[i * 4 + 3] = 255; // icons older than alpha channels
            }
            ok = 1;
        }
        ReleaseDC(NULL, dc);
        if (info.hbmColor) DeleteObject(info.hbmColor);
        DeleteObject(info.hbmMask);
    }
    DestroyIcon(icon);
    return ok;
}

// ------------------------------------------------------------------------------ window and tray

void vapor_chat_moved(void); // in vapor_chat.c

HWND vapor_main_window(void) { return g_main; }

static BOOL CALLBACK find_main(HWND h, LPARAM unused) {
    (void)unused;
    // The app window is the only one on this thread with a title bar.
    if ((GetWindowLongPtrW(h, GWL_STYLE) & WS_CAPTION) != WS_CAPTION) return TRUE;
    g_main = h;
    return FALSE;
}

static HICON own_icon(int metric_x, int metric_y) {
    return LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(metric_x),
                      GetSystemMetrics(metric_y), LR_SHARED);
}

// Finds the app window, gives it the icon that build.ps1 stores in the .exe, and paints its
// title bar `rgb`. Returns 0 until the window exists.
static WNDPROC g_page_proc;

// The UI package moves a page 24 points for each notch of the wheel. That is one line, so this
// makes it as many lines as Windows is set to.
static LRESULT CALLBACK page_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_MOUSEWHEEL) {
        UINT lines = 3;
        SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
        if (lines > 20) lines = 20; // "one screen at a time" is a very large number
        int delta = GET_WHEEL_DELTA_WPARAM(wp) * (int)lines;
        if (delta > 32000) delta = 32000;
        if (delta < -32000) delta = -32000;
        wp = MAKEWPARAM(LOWORD(wp), (WORD)(short)delta);
    }
    // The chat keeps the keyboard until something else takes it.
    if (msg == WM_LBUTTONDOWN && GetFocus() != h) SetFocus(h);
    if (msg == WM_MOVE) vapor_chat_moved();
    return CallWindowProcW(g_page_proc, h, msg, wp, lp);
}

int32_t vapor_dress_window(uint32_t rgb) {
    EnumThreadWindows(GetCurrentThreadId(), find_main, 0);
    if (!g_main) return 0;
    if (!g_page_proc) g_page_proc = (WNDPROC)SetWindowLongPtrW(g_main, GWLP_WNDPROC, (LONG_PTR)page_proc);
    HICON large = own_icon(SM_CXICON, SM_CYICON), tiny = own_icon(SM_CXSMICON, SM_CYSMICON);
    if (large) SendMessageW(g_main, WM_SETICON, ICON_BIG, (LPARAM)large);
    if (tiny) SendMessageW(g_main, WM_SETICON, ICON_SMALL, (LPARAM)tiny);
    BOOL     dark = TRUE;
    COLORREF bar = RGB(rgb >> 16 & 255, rgb >> 8 & 255, rgb & 255), ink = RGB(150, 158, 168);
    // Windows 10 has no caption colours and ignores these.
    DwmSetWindowAttribute(g_main, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
    DwmSetWindowAttribute(g_main, DWMWA_CAPTION_COLOR, &bar, sizeof bar);
    DwmSetWindowAttribute(g_main, DWMWA_TEXT_COLOR, &ink, sizeof ink);
    // The page has the name and icon right below, so the title bar doesn't repeat them.
    WTA_OPTIONS bare = {.dwFlags = WTNCA_NODRAWCAPTION | WTNCA_NODRAWICON, .dwMask = WTNCA_NODRAWCAPTION | WTNCA_NODRAWICON};
    SetWindowThemeAttribute(g_main, WTA_NONCLIENT, &bare, sizeof bare);
    return 1;
}

// Brings the app window to the front.
void vapor_front(void) {
    if (!g_main) return;
    if (IsIconic(g_main)) ShowWindow(g_main, SW_RESTORE);
    SetForegroundWindow(g_main);
}

// Reads the main window's normal position/size and whether it is maximized. Returns 1 on success.
int32_t vapor_window_get(int32_t *x, int32_t *y, int32_t *w, int32_t *h, int32_t *max) {
    if (!g_main) return 0;
    WINDOWPLACEMENT wp = { .length = sizeof wp };
    if (!GetWindowPlacement(g_main, &wp)) return 0;
    RECT r = wp.rcNormalPosition;
    if (r.right - r.left < 760 || r.bottom - r.top < 560) return 0;
    *x = r.left;
    *y = r.top;
    *w = r.right - r.left;
    *h = r.bottom - r.top;
    *max = wp.showCmd == SW_SHOWMAXIMIZED ? 1 : 0;
    return 1;
}

// Restores the main window's position and size when it sits on a connected monitor.
int32_t vapor_window_set(int32_t x, int32_t y, int32_t w, int32_t h, int32_t max) {
    if (!g_main || w < 760 || h < 560) return 0;
    RECT rc = { x, y, x + w, y + h };
    if (!MonitorFromRect(&rc, MONITOR_DEFAULTTONULL)) return 0;
    WINDOWPLACEMENT wp = { .length = sizeof wp };
    if (!GetWindowPlacement(g_main, &wp)) return 0;
    wp.rcNormalPosition = rc;
    wp.showCmd = max ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
    return SetWindowPlacement(g_main, &wp) ? 1 : 0;
}

#define TRAY_OPEN      1u
#define TRAY_QUIT      2u
#define TRAY_NOTICE    4u // a notification was clicked
#define TRAY_GAME_BASE 16u
#define TRAY_MAX_GAMES 5u
#define WM_TRAY        (WM_APP + 1)
#define WM_REOPEN      (WM_APP + 2)
static const wchar_t TRAY_CLASS[] = L"VaporTray";

static HWND            g_tray;
static bool            g_tray_on;
static uint32_t        g_tray_said;
static wchar_t         g_tray_games[TRAY_MAX_GAMES][128];
static uint32_t        g_tray_game_count;
static int32_t         g_tray_game_picked = -1;
static UINT            g_taskbar_made;
static NOTIFYICONDATAW g_nid;
// Without a tray icon of its own, a notification brings one along until this time.
static uint64_t        g_notice_until;

// Updates the quick-launch games shown in the tray context menu (newline-separated UTF-8 names).
void vapor_tray_games(const uint8_t *names, size_t len) {
    g_tray_game_count = 0;
    if (!names || len == 0) return;
    size_t at = 0;
    while (at < len && g_tray_game_count < TRAY_MAX_GAMES) {
        size_t end = at;
        while (end < len && names[end] != '\n') end++;
        if (end > at) {
            wchar_t *w = widen(names + at, end - at);
            if (w) {
                wchar_t *dst = g_tray_games[g_tray_game_count];
                size_t   j = 0;
                for (size_t i = 0; w[i] && j + 2 < 128; i++) {
                    if (w[i] == L'&') { dst[j++] = L'&'; dst[j++] = L'&'; }
                    else if (w[i] >= L' ') dst[j++] = w[i];
                }
                dst[j] = 0;
                if (j > 0) g_tray_game_count++;
                free(w);
            }
        }
        at = end + 1;
    }
}

// Index of the quick-launch game chosen from the tray menu since the last call, or -1.
int32_t vapor_tray_game(void) {
    int32_t picked = g_tray_game_picked;
    g_tray_game_picked = -1;
    return picked;
}

static void tray_menu(HWND h) {
    HMENU m = CreatePopupMenu();
    if (!m) return;
    AppendMenuW(m, MF_STRING, TRAY_OPEN, L"Open Vapor");
    if (g_tray_game_count > 0) {
        AppendMenuW(m, MF_SEPARATOR, 0, NULL);
        for (uint32_t i = 0; i < g_tray_game_count; i++) {
            wchar_t label[160];
            swprintf_s(label, 160, L"Play %s", g_tray_games[i]);
            AppendMenuW(m, MF_STRING, TRAY_GAME_BASE + i, label);
        }
    }
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, TRAY_QUIT, L"Quit");
    SetMenuDefaultItem(m, TRAY_OPEN, FALSE);
    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(h); // so that clicking elsewhere closes the menu
    UINT cmd = (UINT)TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, p.x, p.y, 0, h, NULL);
    if (cmd >= TRAY_GAME_BASE && cmd < TRAY_GAME_BASE + g_tray_game_count) g_tray_game_picked = (int32_t)(cmd - TRAY_GAME_BASE);
    else g_tray_said |= cmd;
    PostMessageW(h, WM_NULL, 0, 0);
    DestroyMenu(m);
}

static LRESULT CALLBACK tray_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_TRAY) {
        UINT what = LOWORD(lp);
        if (what == NIN_SELECT || what == NIN_KEYSELECT) g_tray_said |= TRAY_OPEN;
        if (what == NIN_BALLOONUSERCLICK) g_tray_said |= TRAY_OPEN | TRAY_NOTICE;
        if (what == WM_CONTEXTMENU) tray_menu(h);
        return 0;
    }
    if (msg == WM_REOPEN) { g_tray_said |= TRAY_OPEN; return 0; }
    // Vapor's installer asks this way, because closing the main window may only hide it.
    if (msg == WM_CLOSE) { g_tray_said |= TRAY_QUIT; return 0; }
    // Explorer restarted, so its icons are gone.
    if (g_taskbar_made && msg == g_taskbar_made && g_tray_on) {
        Shell_NotifyIconW(NIM_ADD, &g_nid);
        Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// Claims this copy of Vapor. Returns 0, after asking the running one to show itself, when this
// program is already running for this user.
int32_t vapor_only_copy(void) {
    wchar_t name[MAX_PATH + 16] = L"Local\\Vapor-", path[MAX_PATH];
    DWORD   n = GetModuleFileNameW(NULL, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return 1;
    CharLowerW(path);
    for (wchar_t *c = path; *c; c++) if (*c == L'\\') *c = L'/';
    wcscat_s(name, MAX_PATH + 16, path);
    CreateMutexW(NULL, FALSE, name); // held until this process ends
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(TRAY_CLASS, path);
        if (other) {
            DWORD pid = 0;
            GetWindowThreadProcessId(other, &pid);
            AllowSetForegroundWindow(pid);
            PostMessageW(other, WM_REOPEN, 0, 0);
            return 0;
        }
    }
    WNDCLASSW wc = { .lpfnWndProc = tray_proc, .hInstance = GetModuleHandleW(NULL), .lpszClassName = TRAY_CLASS };
    RegisterClassW(&wc);
    g_taskbar_made = RegisterWindowMessageW(L"TaskbarCreated");
    g_tray = CreateWindowExW(WS_EX_TOOLWINDOW, TRAY_CLASS, path, WS_POPUP, 0, 0, 0, 0, NULL, NULL, wc.hInstance, NULL);
    return 1;
}

// Shows the tray icon for 1, and removes it for 0 once no notification needs it, or at once for
// anything else. Returns 1 when there is one.
int32_t vapor_tray(int32_t want) {
    if (!g_tray) return 0;
    bool on = want == 1 || (want == 0 && GetTickCount64() < g_notice_until);
    if (on && !g_tray_on) {
        g_nid = (NOTIFYICONDATAW){ .cbSize = sizeof g_nid, .hWnd = g_tray, .uID = 1, .uCallbackMessage = WM_TRAY,
                                   .uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP, .uVersion = NOTIFYICON_VERSION_4 };
        g_nid.hIcon = own_icon(SM_CXSMICON, SM_CYSMICON);
        wcscpy_s(g_nid.szTip, 128, L"Vapor");
        g_tray_on = Shell_NotifyIconW(NIM_ADD, &g_nid);
        if (g_tray_on) Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
    } else if (!on && g_tray_on) {
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        g_tray_on = false;
    }
    return g_tray_on;
}

// What was chosen from the tray since the last call, as a sum of the TRAY_ values.
uint32_t vapor_tray_said(void) {
    uint32_t said = g_tray_said;
    g_tray_said = 0;
    return said;
}

// 1 when Vapor's window is the one in use.
int32_t vapor_in_front(void) {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

// A Windows notification from the tray icon.
int32_t vapor_notify(const uint8_t *text, size_t len) {
    g_notice_until = GetTickCount64() + 20000;
    if (!g_tray_on && !vapor_tray(0)) return 0;
    wchar_t *w = widen(text, len);
    if (!w) return 0;
    NOTIFYICONDATAW n = g_nid;
    n.uFlags = NIF_INFO;
    n.dwInfoFlags = NIIF_USER | NIIF_NOSOUND;
    wcscpy_s(n.szInfoTitle, 64, L"Vapor");
    wcsncpy_s(n.szInfo, 256, w, _TRUNCATE);
    free(w);
    return Shell_NotifyIconW(NIM_MODIFY, &n);
}

// ----------------------------------------------------------------------------- start with Windows

static const wchar_t RUN_KEY[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

// This program's own command line in the Run key.
static bool run_command(wchar_t *out, size_t cap) {
    wchar_t path[MAX_PATH];
    DWORD   n = GetModuleFileNameW(NULL, path, MAX_PATH);
    return n > 0 && n < MAX_PATH && swprintf_s(out, cap, L"\"%s\"", path) > 0;
}

// `want` 1 or 0 turns starting with Windows on or off, and anything else only asks.
// Returns 1 when it is on for this copy of Vapor.
int32_t vapor_autostart(int32_t want) {
    wchar_t cmd[MAX_PATH + 4], have[MAX_PATH + 4];
    if (!run_command(cmd, MAX_PATH + 4)) return 0;
    if (want == 1)
        RegSetKeyValueW(HKEY_CURRENT_USER, RUN_KEY, L"Vapor", REG_SZ, cmd, (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t)));
    DWORD size = sizeof have;
    bool  on = RegGetValueW(HKEY_CURRENT_USER, RUN_KEY, L"Vapor", RRF_RT_REG_SZ, NULL, have, &size) == ERROR_SUCCESS &&
              _wcsicmp(have, cmd) == 0;
    if (want == 0 && on) {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN_KEY, L"Vapor");
        on = false;
    }
    return on;
}

// ----------------------------------------------------------------------------------------- fonts

// Inter, under the SIL Open Font License (assets/fonts/OFL.txt).
static const uint8_t FONT_REGULAR[] = {
#embed "../assets/fonts/Inter-Regular.ttf"
};
static const uint8_t FONT_MEDIUM[] = {
#embed "../assets/fonts/Inter-Medium.ttf"
};
static const uint8_t FONT_SEMIBOLD[] = {
#embed "../assets/fonts/Inter-SemiBold.ttf"
};
static const uint8_t FONT_BOLD[] = {
#embed "../assets/fonts/Inter-Bold.ttf"
};
static const uint8_t FONT_DISPLAY[] = {
#embed "../assets/fonts/InterDisplay-Bold.ttf"
};

// The size of bundled font `ix`, copied to `out` when it fits. 0 past the last one.
uint64_t vapor_font(uint32_t ix, uint8_t *out, size_t cap) {
    static const struct { const uint8_t *data; size_t len; } fonts[] = {
        { FONT_REGULAR, sizeof FONT_REGULAR }, { FONT_MEDIUM, sizeof FONT_MEDIUM }, { FONT_SEMIBOLD, sizeof FONT_SEMIBOLD },
        { FONT_BOLD, sizeof FONT_BOLD }, { FONT_DISPLAY, sizeof FONT_DISPLAY },
    };
    if (ix >= sizeof fonts / sizeof *fonts) return 0;
    if (cap >= fonts[ix].len) memcpy(out, fonts[ix].data, fonts[ix].len);
    return fonts[ix].len;
}
