// Downloads an installer to a file, on its own thread, and checks that it is the one its release
// describes. Nothing here runs it. Vapor's own update, Boys Night and the Apps page each have a
// slot, so they can download at the same time without sharing anything.

#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Slot 0 is Vapor's own update from GitHub, which redirects its downloads. Slot 1 is Boys Night,
// whose private server is asked directly: never through a proxy, and never sent anywhere else.
// Slot 2 is a program from the Apps page, from GitHub like Vapor's update.
enum { SLOTS = 3 };
static const struct { uint64_t most; bool direct; } RULES[SLOTS] = {
    { 200ull * 1024 * 1024, false },
    { 1024ull * 1024 * 1024, true },
    { 512ull * 1024 * 1024, false },
};

enum { UPDATE_IDLE, UPDATE_WORKING, UPDATE_READY, UPDATE_FAILED };

typedef struct Download {
    wchar_t  url[1024];
    wchar_t  path[MAX_PATH];
    uint8_t  sha[32];
    uint64_t size;
    uint32_t slot;
    uint8_t  buf[65536];
} Download;

static volatile LONG   g_state[SLOTS];
static volatile LONG64 g_got[SLOTS];

// Reads the whole reply into `file`. True when it has exactly the size and the hash it should.
static bool receive(HINTERNET req, HANDLE file, BCRYPT_HASH_HANDLE hash, Download *d) {
    uint8_t  sum[32];
    uint64_t got = 0;
    for (;;) {
        DWORD n = 0, wrote = 0;
        if (!WinHttpReadData(req, d->buf, sizeof d->buf, &n)) return false;
        if (n == 0) break;
        got += n;
        if (got > d->size || !WriteFile(file, d->buf, n, &wrote, NULL) || wrote != n) return false;
        if (BCryptHashData(hash, d->buf, n, 0) != 0) return false;
        InterlockedExchange64(&g_got[d->slot], (LONG64)got);
    }
    return got == d->size && BCryptFinishHash(hash, sum, sizeof sum, 0) == 0 && memcmp(sum, d->sha, sizeof sum) == 0;
}

static bool download(Download *d) {
    wchar_t            host[256], part[MAX_PATH + 8];
    URL_COMPONENTS     u = { .dwStructSize = sizeof u, .lpszHostName = host, .dwHostNameLength = 256, .dwUrlPathLength = (DWORD)-1 };
    HINTERNET          net = NULL, conn = NULL, req = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    HANDLE             file = INVALID_HANDLE_VALUE;
    DWORD              status = 0, size = sizeof status, never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    bool               direct = RULES[d->slot].direct;
    bool               ok = false;
    wcscpy_s(part, MAX_PATH + 8, d->path);
    wcscat_s(part, MAX_PATH + 8, L".part");
    if (!WinHttpCrackUrl(d->url, 0, 0, &u) || u.nScheme != INTERNET_SCHEME_HTTPS) return false;
    net = WinHttpOpen(L"GameLibrary/1.0", direct ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (net) WinHttpSetTimeouts(net, 8000, 8000, 15000, 20000);
    if (net) conn = WinHttpConnect(net, host, u.nPort, 0);
    // WinHTTP follows redirects, but never from HTTPS to HTTP.
    if (conn) req = WinHttpOpenRequest(conn, L"GET", u.lpszUrlPath, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (req && (!direct || WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof never)) &&
        WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, NULL, 0, 0, 0) && WinHttpReceiveResponse(req, NULL) &&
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
    Download *d = ctx;
    LONG      end = download(d) ? UPDATE_READY : UPDATE_FAILED;
    InterlockedExchange(&g_state[d->slot], end);
    free(d);
    return 0;
}

static bool copy_text(const uint8_t *s, size_t n, wchar_t *out, int cap) {
    if (!s || n == 0 || n >= (size_t)cap || memchr(s, 0, n)) return false;
    int got = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)n, out, cap - 1);
    if (got > 0) out[got] = 0;
    return got > 0;
}

static int nibble(uint8_t c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }

// Starts fetching `url` into the file `path`, in `slot`. `sha` is its SHA-256 in lowercase hex. Returns 1 if
// it started, and vapor_update_state says how it is going.
int32_t vapor_update_fetch(uint32_t slot, const uint8_t *url, size_t url_len, const uint8_t *path, size_t path_len, const uint8_t *sha,
                           size_t sha_len, uint64_t size) {
    if (slot >= SLOTS || InterlockedCompareExchange(&g_state[slot], 0, 0) == UPDATE_WORKING) return 0;
    if (size == 0 || size > RULES[slot].most || sha_len != 64) return 0;
    Download *d = calloc(1, sizeof *d);
    if (!d) return 0;
    d->size = size;
    d->slot = slot;
    bool ok = copy_text(url, url_len, d->url, 1024) && copy_text(path, path_len, d->path, MAX_PATH);
    for (int i = 0; ok && i < 32; i++) {
        int hi = nibble(sha[i * 2]), lo = nibble(sha[i * 2 + 1]);
        ok = hi >= 0 && lo >= 0;
        d->sha[i] = (uint8_t)(hi << 4 | lo);
    }
    for (wchar_t *c = d->path; *c; c++) if (*c == L'/') *c = L'\\';
    if (ok) {
        InterlockedExchange64(&g_got[slot], 0);
        InterlockedExchange(&g_state[slot], UPDATE_WORKING);
        HANDLE t = CreateThread(NULL, 0, worker, d, 0, NULL);
        if (t) { CloseHandle(t); return 1; }
        InterlockedExchange(&g_state[slot], UPDATE_IDLE);
    }
    free(d);
    return 0;
}

// How `slot` is doing: 0 nothing to tell, 1 downloading, 2 the file is ready, 3 it failed. The last
// two are said once.
int32_t vapor_update_state(uint32_t slot, uint64_t *got) {
    *got = 0;
    if (slot >= SLOTS) return UPDATE_IDLE;
    *got = (uint64_t)InterlockedCompareExchange64(&g_got[slot], 0, 0);
    LONG state = InterlockedCompareExchange(&g_state[slot], 0, 0);
    if (state > UPDATE_WORKING) InterlockedExchange(&g_state[slot], UPDATE_IDLE);
    return state;
}
