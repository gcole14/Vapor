// Downloads the installer of a newer Vapor to a file, on its own thread, and checks that it is
// the one the release describes. Nothing here runs it.

#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MAX_INSTALLER_BYTES (200ull * 1024 * 1024)

enum { UPDATE_IDLE, UPDATE_WORKING, UPDATE_READY, UPDATE_FAILED };

typedef struct Download {
    wchar_t  url[1024];
    wchar_t  path[MAX_PATH];
    uint8_t  sha[32];
    uint64_t size;
} Download;

static volatile LONG   g_state;
static volatile LONG64 g_got;

// Reads the whole reply into `file`. True when it has exactly the size and the hash it should.
static bool receive(HINTERNET req, HANDLE file, BCRYPT_HASH_HANDLE hash, const Download *d) {
    static uint8_t buf[65536]; // one download at a time
    uint8_t        sum[32];
    uint64_t       got = 0;
    for (;;) {
        DWORD n = 0, wrote = 0;
        if (!WinHttpReadData(req, buf, sizeof buf, &n)) return false;
        if (n == 0) break;
        got += n;
        if (got > d->size || !WriteFile(file, buf, n, &wrote, NULL) || wrote != n) return false;
        if (BCryptHashData(hash, buf, n, 0) != 0) return false;
        InterlockedExchange64(&g_got, (LONG64)got);
    }
    return got == d->size && BCryptFinishHash(hash, sum, sizeof sum, 0) == 0 && memcmp(sum, d->sha, sizeof sum) == 0;
}

static bool download(const Download *d) {
    wchar_t            host[256], part[MAX_PATH + 8];
    URL_COMPONENTS     u = { .dwStructSize = sizeof u, .lpszHostName = host, .dwHostNameLength = 256, .dwUrlPathLength = (DWORD)-1 };
    HINTERNET          net = NULL, conn = NULL, req = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    HANDLE             file = INVALID_HANDLE_VALUE;
    DWORD              status = 0, size = sizeof status;
    bool               ok = false;
    wcscpy_s(part, MAX_PATH + 8, d->path);
    wcscat_s(part, MAX_PATH + 8, L".part");
    if (!WinHttpCrackUrl(d->url, 0, 0, &u) || u.nScheme != INTERNET_SCHEME_HTTPS) return false;
    net = WinHttpOpen(L"GameLibrary/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (net) WinHttpSetTimeouts(net, 8000, 8000, 15000, 20000);
    if (net) conn = WinHttpConnect(net, host, u.nPort, 0);
    // WinHTTP follows redirects, but never from HTTPS to HTTP.
    if (conn) req = WinHttpOpenRequest(conn, L"GET", u.lpszUrlPath, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (req && WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, NULL, 0, 0, 0) && WinHttpReceiveResponse(req, NULL) &&
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                            WINHTTP_NO_HEADER_INDEX) &&
        status == 200 && BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, NULL, 0, NULL, 0, 0) == 0) {
        file = CreateFileW(part, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        ok = file != INVALID_HANDLE_VALUE && receive(req, file, hash, d);
    }
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    if (hash) BCryptDestroyHash(hash);
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    if (net) WinHttpCloseHandle(net);
    if (ok) ok = MoveFileExW(part, d->path, MOVEFILE_REPLACE_EXISTING);
    if (!ok) DeleteFileW(part);
    return ok;
}

static DWORD WINAPI worker(void *ctx) {
    InterlockedExchange(&g_state, download(ctx) ? UPDATE_READY : UPDATE_FAILED);
    free(ctx);
    return 0;
}

static bool copy_text(const uint8_t *s, size_t n, wchar_t *out, int cap) {
    if (!s || n == 0 || n >= (size_t)cap || memchr(s, 0, n)) return false;
    int got = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)n, out, cap - 1);
    if (got > 0) out[got] = 0;
    return got > 0;
}

static int nibble(uint8_t c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }

// Starts fetching `url` into the file `path`. `sha` is its SHA-256 in lowercase hex. Returns 1 if
// it started, and vapor_update_state says how it is going.
int32_t vapor_update_fetch(const uint8_t *url, size_t url_len, const uint8_t *path, size_t path_len, const uint8_t *sha, size_t sha_len,
                           uint64_t size) {
    if (InterlockedCompareExchange(&g_state, 0, 0) == UPDATE_WORKING || size == 0 || size > MAX_INSTALLER_BYTES || sha_len != 64) return 0;
    Download *d = calloc(1, sizeof *d);
    if (!d) return 0;
    d->size = size;
    bool ok = copy_text(url, url_len, d->url, 1024) && copy_text(path, path_len, d->path, MAX_PATH);
    for (int i = 0; ok && i < 32; i++) {
        int hi = nibble(sha[i * 2]), lo = nibble(sha[i * 2 + 1]);
        ok = hi >= 0 && lo >= 0;
        d->sha[i] = (uint8_t)(hi << 4 | lo);
    }
    for (wchar_t *c = d->path; *c; c++) if (*c == L'/') *c = L'\\';
    if (ok) {
        InterlockedExchange64(&g_got, 0);
        InterlockedExchange(&g_state, UPDATE_WORKING);
        HANDLE t = CreateThread(NULL, 0, worker, d, 0, NULL);
        if (t) { CloseHandle(t); return 1; }
        InterlockedExchange(&g_state, UPDATE_IDLE);
    }
    free(d);
    return 0;
}

// 0 nothing to tell, 1 downloading, 2 the file is ready, 3 it failed. The last two are said once.
int32_t vapor_update_state(uint64_t *got) {
    *got = (uint64_t)InterlockedCompareExchange64(&g_got, 0, 0);
    LONG state = InterlockedCompareExchange(&g_state, 0, 0);
    if (state > UPDATE_WORKING) InterlockedExchange(&g_state, UPDATE_IDLE);
    return state;
}
