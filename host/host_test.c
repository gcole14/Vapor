// Tests for the parts of vapor_update.c and vapor_host.c that the Blood tests can't reach: two
// downloads at once, checksums, and how an installer ended. A made-up WinHTTP stands in for the
// network. `build.ps1 -Test` builds and runs this.

#include <winsock2.h>
#include <windows.h>
#include <winhttp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct Fake { bool direct, never; const char *body; size_t len, at; DWORD status; } Fake;

static HINTERNET WINAPI fake_open(LPCWSTR agent, DWORD access, LPCWSTR proxy, LPCWSTR bypass, DWORD flags) {
    (void)agent; (void)proxy; (void)bypass; (void)flags;
    Fake *f = calloc(1, sizeof *f);
    f->direct = access == WINHTTP_ACCESS_TYPE_NO_PROXY;
    return f;
}
static HINTERNET WINAPI fake_connect(HINTERNET net, LPCWSTR host, INTERNET_PORT port, DWORD zero) {
    (void)host; (void)port; (void)zero;
    return net;
}

static char g_large[3000000];
static bool g_was_direct[2], g_was_never[2]; // by which of the two files was asked for

static HINTERNET WINAPI fake_request(HINTERNET conn, LPCWSTR verb, LPCWSTR path, LPCWSTR version, LPCWSTR from, LPCWSTR *types, DWORD flags) {
    (void)verb; (void)version; (void)from; (void)types; (void)flags;
    Fake *f = conn;
    f->status = wcsstr(path, L"moved") ? 302 : 200;
    f->body = wcsstr(path, L"vapor") ? g_large : g_large + 1000000;
    f->len = wcsstr(path, L"vapor") ? 1000000 : 2000000;
    return f;
}
static BOOL WINAPI fake_option(HINTERNET h, DWORD what, LPVOID value, DWORD size) {
    (void)size;
    if (what == WINHTTP_OPTION_REDIRECT_POLICY) ((Fake *)h)->never = *(DWORD *)value == WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    return TRUE;
}
static BOOL WINAPI fake_send(HINTERNET h, LPCWSTR head, DWORD n, LPVOID body, DWORD len, DWORD total, DWORD_PTR ctx) {
    (void)head; (void)n; (void)body; (void)len; (void)total; (void)ctx;
    Fake *f = h;
    int   ix = f->body == g_large ? 0 : 1;
    g_was_direct[ix] = f->direct;
    g_was_never[ix] = f->never;
    return TRUE;
}
static BOOL WINAPI fake_receive(HINTERNET h, LPVOID zero) { (void)h; (void)zero; return TRUE; }
static BOOL WINAPI fake_headers(HINTERNET h, DWORD what, LPCWSTR name, LPVOID out, LPDWORD size, LPDWORD ix) {
    (void)what; (void)name; (void)size; (void)ix;
    *(DWORD *)out = ((Fake *)h)->status;
    return TRUE;
}
static BOOL WINAPI fake_read(HINTERNET h, LPVOID out, DWORD cap, LPDWORD got) {
    Fake  *f = h;
    size_t n = f->len - f->at;
    if (n > cap) n = cap;
    if (n > 20000) n = 20000;
    memcpy(out, f->body + f->at, n);
    f->at += n;
    *got = (DWORD)n;
    Sleep(1); // so that two downloads take turns
    return TRUE;
}
static BOOL WINAPI fake_timeouts(HINTERNET h, int a, int b, int c, int d) { (void)h; (void)a; (void)b; (void)c; (void)d; return TRUE; }
static BOOL WINAPI fake_close(HINTERNET h) { (void)h; return TRUE; }

#define WinHttpOpen           fake_open
#define WinHttpConnect        fake_connect
#define WinHttpOpenRequest    fake_request
#define WinHttpSetOption      fake_option
#define WinHttpSendRequest    fake_send
#define WinHttpReceiveResponse fake_receive
#define WinHttpQueryHeaders   fake_headers
#define WinHttpReadData       fake_read
#define WinHttpSetTimeouts    fake_timeouts
#define WinHttpCloseHandle    fake_close
#include "vapor_update.c"

int32_t vapor_installer_start(uint32_t slot, const uint8_t *exe, size_t exe_len, const uint8_t *args, size_t args_len);
int32_t vapor_installer_state(uint32_t slot, uint32_t *code);
int32_t vapor_pid_alive(uint32_t pid);
void    vapor_tray_games(const uint8_t *names, size_t len);
int32_t vapor_tray_game(void);
void    vapor_chat_moved(void) {}

static int g_bad;
#define CHECK(x) do { if (!(x)) { printf("host_test.c:%d: %s\n", __LINE__, #x); g_bad++; } } while (0)

static void hash_of(const char *p, size_t n, char out[65]) {
    uint8_t sum[32];
    BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, (PUCHAR)p, (ULONG)n, sum, 32);
    for (int i = 0; i < 32; i++) sprintf_s(out + i * 2, 3, "%02x", sum[i]);
}

static int32_t start(uint32_t slot, const char *url, const char *path, const char *sha, uint64_t size) {
    return vapor_update_fetch(slot, (const uint8_t *)url, strlen(url), (const uint8_t *)path, strlen(path), (const uint8_t *)sha, strlen(sha), size);
}

// Waits for a slot to finish. Its progress may never pass `most`.
static int32_t wait_for(uint32_t slot, uint64_t most) {
    for (int i = 0; i < 6000; i++) {
        uint64_t got = 0;
        int32_t  state = vapor_update_state(slot, &got);
        CHECK(got <= most);
        if (state > UPDATE_WORKING) return state;
        Sleep(5);
    }
    return UPDATE_WORKING;
}

static bool holds(const char *path, const char *want, size_t n) {
    FILE *f = NULL;
    if (fopen_s(&f, path, "rb")) return false;
    char  *have = malloc(n + 1);
    size_t got = fread(have, 1, n + 1, f);
    bool   same = got == n && memcmp(have, want, n) == 0;
    free(have);
    fclose(f);
    return same;
}

static bool there(const char *path) { return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES; }

int main(int argc, char **argv) {
    // This program also plays the installer: it ends with the code it is given.
    if (argc == 3 && strcmp(argv[1], "/EXIT") == 0) { Sleep(200); return atoi(argv[2]); }

    char dir[MAX_PATH], vapor[MAX_PATH + 32], game[MAX_PATH + 32], part[MAX_PATH + 40], sha_v[65], sha_g[65];
    GetTempPathA(MAX_PATH, dir);
    sprintf_s(vapor, sizeof vapor, "%svapor-test-%lu.exe", dir, GetCurrentProcessId());
    sprintf_s(game, sizeof game, "%snight-test-%lu.exe", dir, GetCurrentProcessId());
    sprintf_s(part, sizeof part, "%s.part", game);
    for (size_t i = 0; i < sizeof g_large; i++) g_large[i] = (char)(i * 31 + i / 977);
    hash_of(g_large, 1000000, sha_v);
    hash_of(g_large + 1000000, 2000000, sha_g);
    const char *URL_V = "https://example.invalid/vapor.exe", *URL_G = "https://example.invalid:8443/games/night.exe";

    // Both at once, each with its own bytes, progress and end.
    CHECK(start(0, URL_V, vapor, sha_v, 1000000) == 1);
    CHECK(start(1, URL_G, game, sha_g, 2000000) == 1);
    CHECK(start(0, URL_V, vapor, sha_v, 1000000) == 0 && start(1, URL_G, game, sha_g, 2000000) == 0);
    CHECK(wait_for(0, 1000000) == UPDATE_READY);
    CHECK(wait_for(1, 2000000) == UPDATE_READY);
    CHECK(holds(vapor, g_large, 1000000) && holds(game, g_large + 1000000, 2000000));
    uint64_t got = 0;
    CHECK(vapor_update_state(0, &got) == UPDATE_IDLE && got == 1000000);
    CHECK(vapor_update_state(1, &got) == UPDATE_IDLE && got == 2000000);
    // Vapor's own update goes the way it always has.
    CHECK(!g_was_direct[0] && !g_was_never[0] && g_was_direct[1] && g_was_never[1]);
    DeleteFileA(vapor);
    DeleteFileA(game);

    // The wrong checksum, while the other download is fine.
    CHECK(start(0, URL_V, vapor, sha_v, 1000000) == 1 && start(1, URL_G, game, sha_v, 2000000) == 1);
    CHECK(wait_for(1, 2000000) == UPDATE_FAILED && wait_for(0, 1000000) == UPDATE_READY);
    CHECK(there(vapor) && !there(game) && !there(part));
    DeleteFileA(vapor);

    // More or fewer bytes than promised, and a redirect.
    CHECK(start(1, URL_G, game, sha_g, 1999999) == 1 && wait_for(1, 2000000) == UPDATE_FAILED);
    CHECK(start(1, URL_G, game, sha_g, 2000001) == 1 && wait_for(1, 2000000) == UPDATE_FAILED);
    CHECK(start(1, "https://example.invalid/moved", game, sha_g, 2000000) == 1 && wait_for(1, 2000000) == UPDATE_FAILED);
    CHECK(start(1, "http://example.invalid/night.exe", game, sha_g, 2000000) == 1 && wait_for(1, 2000000) == UPDATE_FAILED);
    CHECK(!there(game) && !there(part));

    // Boys Night may be as large as 1 GB. Vapor's own limit is still 200 MB.
    CHECK(start(0, URL_V, vapor, sha_v, 200ull * 1024 * 1024 + 1) == 0);
    CHECK(start(1, URL_G, game, sha_g, 1024ull * 1024 * 1024 + 1) == 0 && start(3, URL_G, game, sha_g, 5) == 0);
    CHECK(start(1, URL_G, game, sha_g, 1024ull * 1024 * 1024) == 1 && wait_for(1, 2000000) == UPDATE_FAILED);

    // The Apps page downloads from GitHub, the way Vapor's own update does.
    CHECK(start(2, URL_V, vapor, sha_v, 512ull * 1024 * 1024 + 1) == 0);
    CHECK(start(2, URL_V, vapor, sha_v, 1000000) == 1 && wait_for(2, 1000000) == UPDATE_READY && !g_was_direct[0] && !g_was_never[0]);
    DeleteFileA(vapor);

    // An installer's exit code is told once, after it has ended.
    char me[MAX_PATH];
    GetModuleFileNameA(NULL, me, MAX_PATH);
    for (uint32_t want = 0; want < 8; want += 7) {
        char     args[16];
        uint32_t code = 99;
        sprintf_s(args, sizeof args, "/EXIT %u", want);
        CHECK(vapor_installer_start(1, (const uint8_t *)me, strlen(me), (const uint8_t *)args, strlen(args)) == 1);
        CHECK(vapor_installer_start(1, (const uint8_t *)me, strlen(me), (const uint8_t *)args, strlen(args)) == 0);
        CHECK(vapor_installer_state(1, &code) == 1);
        int32_t state = 1;
        for (int i = 0; i < 2000 && state == 1; i++) { Sleep(5); state = vapor_installer_state(1, &code); }
        CHECK(state == 2 && code == want);
        CHECK(vapor_installer_state(1, &code) == 0);
    }
    CHECK(vapor_installer_start(1, (const uint8_t *)game, strlen(game), NULL, 0) == 0);

    // Two installers at once keep their own ends.
    uint32_t one = 99, two = 99;
    CHECK(vapor_installer_start(1, (const uint8_t *)me, strlen(me), (const uint8_t *)"/EXIT 3", 7) == 1);
    CHECK(vapor_installer_start(2, (const uint8_t *)me, strlen(me), (const uint8_t *)"/EXIT 4", 7) == 1);
    CHECK(vapor_installer_start(3, (const uint8_t *)me, strlen(me), (const uint8_t *)"/EXIT 5", 7) == 0);
    int32_t first = 1, second = 1;
    for (int i = 0; i < 2000 && (first == 1 || second == 1); i++) {
        Sleep(5);
        if (first == 1) first = vapor_installer_state(1, &one);
        if (second == 1) second = vapor_installer_state(2, &two);
    }
    CHECK(first == 2 && one == 3 && second == 2 && two == 4);

    // Process tracking and tray quick-launch helpers.
    CHECK(vapor_pid_alive(GetCurrentProcessId()) == 1);
    CHECK(vapor_pid_alive(0) == 0);
    const char *tray_list = "Elden Ring\nHades & Co\nMinecraft";
    vapor_tray_games((const uint8_t *)tray_list, strlen(tray_list));
    CHECK(vapor_tray_game() == -1);

    puts(g_bad ? "host tests failed" : "ok: host tests");
    return g_bad != 0;
}
