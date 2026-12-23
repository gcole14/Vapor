// Steam's own web chat, shown inside Vapor's window by Microsoft Edge WebView2.
//
// Vapor draws above its child windows, so the page leaves a clear hole where the chat goes and the
// chat's window lies under it. Vapor picks which friend's chat is open, and learns the page's
// address and title. It doesn't read, write or send messages.
//
// Threading: everything here runs on the UI thread. WebView2 calls back on that thread too.

#include <windows.h>
#include <ole2.h>
#include <shellapi.h>
#include <winhttp.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#include "webview2/WebView2.h"
#pragma clang diagnostic pop

HWND vapor_main_window(void);

#define CHAT_URL L"https://steamcommunity.com/chat/"

// What vapor_chat_state reports. ui_friends.blood has the same list.
enum { CHAT_OFF, CHAT_LOADING, CHAT_SIGN_IN, CHAT_READY, CHAT_NO_RUNTIME, CHAT_FAILED };

static HWND                    g_frame;
static ICoreWebView2Controller *g_ctl;
static ICoreWebView2           *g_page;
static int32_t                 g_state;
static bool                    g_shown, g_groups;
static RECT                    g_at;
static uint32_t                g_back;       // the page's colour, 0xRRGGBB
static char                    g_friend[24]; // the SteamID to open once the chat is ready
static char                    g_title[512];
static uint32_t                g_title_turn;

// Interface IDs from WebView2.h, which only gives them to C++.
static const IID IID_SETTINGS3   = { 0xfdb5ab74, 0xaf33, 0x4854, { 0x84, 0xf0, 0x0a, 0x63, 0x1d, 0xeb, 0x5e, 0xba } };
static const IID IID_SETTINGS4   = { 0xcb56846c, 0x4168, 0x4d53, { 0xb0, 0x4f, 0x03, 0xb6, 0xd6, 0x79, 0x6f, 0xf2 } };
static const IID IID_CONTROLLER2 = { 0xc979903e, 0xd4ca, 0x4228, { 0x92, 0xeb, 0x47, 0xee, 0x3f, 0xa9, 0x6e, 0xab } };
static const IID IID_PAGE13      = { 0xf75f09a8, 0x667e, 0x4983, { 0x88, 0xd6, 0xc8, 0x77, 0x3f, 0x31, 0x5e, 0x84 } };
static const IID IID_PROFILE2    = { 0xfa740d4b, 0x5eae, 0x4344, { 0xa8, 0xad, 0x74, 0xbe, 0x31, 0x92, 0x53, 0x97 } };

// ------------------------------------------------------------------------------ page and script

// Hides the parts of the chat page that Vapor draws itself: Steam's links and its friends list.
// The list comes back for group chats. If Steam renames these, they show and the chat still works.
static const wchar_t SETUP_JS[] =
    L"(()=>{if(window!==top||location.origin!=='https://steamcommunity.com'||!location.pathname.startsWith('/chat'))return;"
    L"window.__bHideHeader=true;"
    L"document.addEventListener('DOMContentLoaded',()=>{const s=document.createElement('style');"
    L"s.textContent='html:not(.vapor-groups) .friendsListContainer,html:not(.vapor-groups) .singleWindowDivider{display:none!important}';"
    L"document.head.append(s)})})()";

// Asks the page to open a chat, with the message Steam's own pages send it. It has to wait until
// the page has signed in and drawn its list.
static const wchar_t OPEN_JS[] =
    L"((id)=>{clearInterval(window.__vaporWait);let n=0;const t=window.__vaporWait=setInterval(()=>{"
    L"const up=document.querySelector('.friendsListContainer');if(!up&&++n<240)return;clearInterval(t);"
    L"if(up)window.postMessage({command:'ShowFriendChatDialog',steamid:id},location.origin)},250)})('%hs')";

static void run_script(const wchar_t *js) { ICoreWebView2_ExecuteScript(g_page, js, NULL); }

static void open_friend(void) {
    if (!g_page || g_state != CHAT_READY || !g_friend[0]) return;
    wchar_t js[640];
    if (swprintf_s(js, 640, OPEN_JS, g_friend) > 0) run_script(js);
    g_friend[0] = 0;
}

static void show_groups(void) {
    if (!g_page || g_state != CHAT_READY) return;
    run_script(g_groups ? L"document.documentElement.classList.add('vapor-groups')"
                        : L"document.documentElement.classList.remove('vapor-groups')");
}

static bool host_is(const wchar_t *host, const wchar_t *name) { return _wcsicmp(host, name) == 0; }

// Whether `uri` is one of Steam's own pages.
static bool is_steam(const wchar_t *uri) {
    wchar_t        host[256];
    URL_COMPONENTS u = { .dwStructSize = sizeof u, .lpszHostName = host, .dwHostNameLength = 256 };
    if (!uri || !WinHttpCrackUrl(uri, 0, 0, &u) || u.nScheme != INTERNET_SCHEME_HTTPS) return false;
    size_t n = wcslen(host), m = wcslen(L".steampowered.com");
    return host_is(host, L"steamcommunity.com") || (n > m && host_is(host + n - m, L".steampowered.com"));
}

static bool is_chat(const wchar_t *uri) {
    size_t n = wcslen(CHAT_URL) - 1; // with or without the last slash
    return uri && _wcsnicmp(uri, CHAT_URL, n) == 0 && (uri[n] == 0 || uri[n] == L'/' || uri[n] == L'?' || uri[n] == L'#');
}

static void open_outside(const wchar_t *uri) {
    if (uri && _wcsnicmp(uri, L"https://", 8) == 0) ShellExecuteW(NULL, L"open", uri, NULL, NULL, SW_SHOWNORMAL);
}

// ------------------------------------------------------------------------------------ callbacks

// Every handler is one static object, so counting references would do nothing.
static HRESULT answer(void *self, REFIID want, const IID *own, void **out) {
    if (IsEqualIID(want, &IID_IUnknown) || IsEqualIID(want, own)) { *out = self; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}

#define HANDLER(name, type, params, ...)                                                                     \
    static HRESULT STDMETHODCALLTYPE name##_invoke params;                                                   \
    static HRESULT STDMETHODCALLTYPE name##_query(type *self, REFIID want, void **out) {                     \
        static const IID own = __VA_ARGS__;                                                                  \
        return answer(self, want, &own, out);                                                                \
    }                                                                                                        \
    static ULONG STDMETHODCALLTYPE name##_ref(type *self) { (void)self; return 2; }                          \
    static type##Vtbl name##_vtbl = { name##_query, name##_ref, name##_ref, name##_invoke };                 \
    static type name = { &name##_vtbl };                                                                     \
    static HRESULT STDMETHODCALLTYPE name##_invoke params

// Links to anywhere but Steam open in the user's browser.
HANDLER(on_start, ICoreWebView2NavigationStartingEventHandler, (ICoreWebView2NavigationStartingEventHandler *self, ICoreWebView2 *page, ICoreWebView2NavigationStartingEventArgs *e),
        { 0x9adbe429, 0xf36d, 0x432b, { 0x9d, 0xdc, 0xf8, 0x88, 0x1f, 0xbd, 0x76, 0xe3 } }) {
    (void)self; (void)page;
    LPWSTR uri = NULL;
    ICoreWebView2NavigationStartingEventArgs_get_Uri(e, &uri);
    if (is_steam(uri)) {
        g_state = CHAT_LOADING;
    } else {
        ICoreWebView2NavigationStartingEventArgs_put_Cancel(e, TRUE);
        BOOL clicked = FALSE;
        ICoreWebView2NavigationStartingEventArgs_get_IsUserInitiated(e, &clicked);
        if (clicked) open_outside(uri);
    }
    CoTaskMemFree(uri);
    return S_OK;
}

HANDLER(on_done, ICoreWebView2NavigationCompletedEventHandler, (ICoreWebView2NavigationCompletedEventHandler *self, ICoreWebView2 *page, ICoreWebView2NavigationCompletedEventArgs *e),
        { 0xd33a35bf, 0x1c49, 0x4f98, { 0x93, 0xab, 0x00, 0x6e, 0x05, 0x33, 0xfe, 0x1c } }) {
    (void)self;
    BOOL                             ok = FALSE;
    COREWEBVIEW2_WEB_ERROR_STATUS why = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
    ICoreWebView2NavigationCompletedEventArgs_get_IsSuccess(e, &ok);
    ICoreWebView2NavigationCompletedEventArgs_get_WebErrorStatus(e, &why);
    if (!ok && why == COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED) return S_OK; // another page is on its way
    LPWSTR uri = NULL;
    ICoreWebView2_get_Source(page, &uri);
    g_state = !ok ? CHAT_FAILED : is_chat(uri) ? CHAT_READY : CHAT_SIGN_IN;
    CoTaskMemFree(uri);
    show_groups();
    open_friend();
    return S_OK;
}

HANDLER(on_window, ICoreWebView2NewWindowRequestedEventHandler, (ICoreWebView2NewWindowRequestedEventHandler *self, ICoreWebView2 *page, ICoreWebView2NewWindowRequestedEventArgs *e),
        { 0xd4c185fe, 0xc81c, 0x4989, { 0x97, 0xaf, 0x2d, 0x3f, 0xa7, 0xab, 0x56, 0x51 } }) {
    (void)self; (void)page;
    LPWSTR uri = NULL;
    BOOL   clicked = FALSE;
    ICoreWebView2NewWindowRequestedEventArgs_get_Uri(e, &uri);
    ICoreWebView2NewWindowRequestedEventArgs_get_IsUserInitiated(e, &clicked);
    ICoreWebView2NewWindowRequestedEventArgs_put_Handled(e, TRUE);
    if (clicked) open_outside(uri);
    CoTaskMemFree(uri);
    return S_OK;
}

HANDLER(on_title, ICoreWebView2DocumentTitleChangedEventHandler, (ICoreWebView2DocumentTitleChangedEventHandler *self, ICoreWebView2 *page, IUnknown *e),
        { 0xf5f2b923, 0x953e, 0x4042, { 0x9f, 0x95, 0xf3, 0xa1, 0x18, 0xe1, 0xaf, 0xd4 } }) {
    (void)self; (void)e;
    LPWSTR title = NULL;
    ICoreWebView2_get_DocumentTitle(page, &title);
    if (g_state == CHAT_READY && title && WideCharToMultiByte(CP_UTF8, 0, title, -1, g_title, sizeof g_title, NULL, NULL) > 0)
        g_title_turn++;
    CoTaskMemFree(title);
    return S_OK;
}

// Ctrl+K belongs to Vapor wherever the keyboard is.
HANDLER(on_key, ICoreWebView2AcceleratorKeyPressedEventHandler, (ICoreWebView2AcceleratorKeyPressedEventHandler *self, ICoreWebView2Controller *ctl, ICoreWebView2AcceleratorKeyPressedEventArgs *e),
        { 0xb29c7e28, 0xfa79, 0x41a8, { 0x8e, 0x44, 0x65, 0x81, 0x1c, 0x76, 0xdc, 0xb2 } }) {
    (void)self; (void)ctl;
    COREWEBVIEW2_KEY_EVENT_KIND kind = COREWEBVIEW2_KEY_EVENT_KIND_KEY_UP;
    UINT                        key = 0;
    ICoreWebView2AcceleratorKeyPressedEventArgs_get_KeyEventKind(e, &kind);
    ICoreWebView2AcceleratorKeyPressedEventArgs_get_VirtualKey(e, &key);
    if (kind == COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN && key == 'K' && GetKeyState(VK_CONTROL) < 0) {
        ICoreWebView2AcceleratorKeyPressedEventArgs_put_Handled(e, TRUE);
        SetFocus(vapor_main_window());
        PostMessageW(vapor_main_window(), WM_KEYDOWN, 'K', 1 | (LPARAM)MapVirtualKeyW('K', MAPVK_VK_TO_VSC) << 16);
    }
    return S_OK;
}

static void let_go(void) {
    if (g_page) ICoreWebView2_Release(g_page);
    if (g_ctl) ICoreWebView2Controller_Release(g_ctl);
    g_page = NULL;
    g_ctl = NULL;
}

HANDLER(on_crash, ICoreWebView2ProcessFailedEventHandler, (ICoreWebView2ProcessFailedEventHandler *self, ICoreWebView2 *page, ICoreWebView2ProcessFailedEventArgs *e),
        { 0x79e0aea4, 0x990b, 0x42d9, { 0xaa, 0x1d, 0x0f, 0xcc, 0x2e, 0x5b, 0xc7, 0xf1 } }) {
    (void)self; (void)page;
    COREWEBVIEW2_PROCESS_FAILED_KIND kind = COREWEBVIEW2_PROCESS_FAILED_KIND_UTILITY_PROCESS_EXITED;
    ICoreWebView2ProcessFailedEventArgs_get_ProcessFailedKind(e, &kind);
    // Helper processes restart by themselves.
    if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED) {
        let_go();
        g_state = CHAT_FAILED;
    } else if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED) {
        g_state = CHAT_FAILED;
    }
    return S_OK;
}

static void set_up(void) {
    ICoreWebView2Settings *set = NULL;
    if (SUCCEEDED(ICoreWebView2_get_Settings(g_page, &set))) {
        ICoreWebView2Settings_put_AreDevToolsEnabled(set, FALSE);
        ICoreWebView2Settings_put_AreHostObjectsAllowed(set, FALSE);
        ICoreWebView2Settings_put_IsWebMessageEnabled(set, FALSE);
        ICoreWebView2Settings_put_IsStatusBarEnabled(set, FALSE);
        ICoreWebView2Settings3 *keys = NULL;
        if (SUCCEEDED(ICoreWebView2Settings_QueryInterface(set, &IID_SETTINGS3, (void **)&keys))) {
            ICoreWebView2Settings3_put_AreBrowserAcceleratorKeysEnabled(keys, FALSE);
            ICoreWebView2Settings3_Release(keys);
        }
        ICoreWebView2Settings4 *saved = NULL;
        if (SUCCEEDED(ICoreWebView2Settings_QueryInterface(set, &IID_SETTINGS4, (void **)&saved))) {
            ICoreWebView2Settings4_put_IsPasswordAutosaveEnabled(saved, FALSE);
            ICoreWebView2Settings4_put_IsGeneralAutofillEnabled(saved, FALSE);
            ICoreWebView2Settings4_Release(saved);
        }
        ICoreWebView2Settings_Release(set);
    }
    ICoreWebView2Controller2 *paint = NULL;
    if (SUCCEEDED(ICoreWebView2Controller_QueryInterface(g_ctl, &IID_CONTROLLER2, (void **)&paint))) {
        COREWEBVIEW2_COLOR c = { 255, (BYTE)(g_back >> 16), (BYTE)(g_back >> 8), (BYTE)g_back };
        ICoreWebView2Controller2_put_DefaultBackgroundColor(paint, c);
        ICoreWebView2Controller2_Release(paint);
    }
    EventRegistrationToken t;
    ICoreWebView2_add_NavigationStarting(g_page, &on_start, &t);
    ICoreWebView2_add_NavigationCompleted(g_page, &on_done, &t);
    ICoreWebView2_add_NewWindowRequested(g_page, &on_window, &t);
    ICoreWebView2_add_DocumentTitleChanged(g_page, &on_title, &t);
    ICoreWebView2_add_ProcessFailed(g_page, &on_crash, &t);
    ICoreWebView2Controller_add_AcceleratorKeyPressed(g_ctl, &on_key, &t);
    ICoreWebView2_AddScriptToExecuteOnDocumentCreated(g_page, SETUP_JS, NULL);
}

static void apply_place(void) {
    if (!g_ctl) return;
    RECT in = { 0, 0, g_at.right - g_at.left, g_at.bottom - g_at.top };
    ICoreWebView2Controller_put_Bounds(g_ctl, in);
    ICoreWebView2Controller_put_IsVisible(g_ctl, g_shown);
}

HANDLER(on_control, ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, (ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *self, HRESULT hr, ICoreWebView2Controller *ctl),
        { 0x6c4819f3, 0xc9b7, 0x4260, { 0x81, 0x27, 0xc9, 0xf5, 0xbd, 0xe7, 0xf6, 0x8c } }) {
    (void)self;
    if (FAILED(hr) || !ctl) { g_state = CHAT_FAILED; return S_OK; }
    g_ctl = ctl;
    ICoreWebView2Controller_AddRef(ctl);
    if (FAILED(ICoreWebView2Controller_get_CoreWebView2(ctl, &g_page)) || !g_page) {
        let_go();
        g_state = CHAT_FAILED;
        return S_OK;
    }
    set_up();
    apply_place();
    ICoreWebView2_Navigate(g_page, CHAT_URL);
    return S_OK;
}

HANDLER(on_environment, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler, (ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *self, HRESULT hr, ICoreWebView2Environment *env),
        { 0x4e8a3389, 0xc9d8, 0x4bd2, { 0xb6, 0xb5, 0x12, 0x4f, 0xee, 0x6c, 0xc1, 0x4d } }) {
    (void)self;
    if (FAILED(hr) || !env || FAILED(ICoreWebView2Environment_CreateCoreWebView2Controller(env, g_frame, &on_control)))
        g_state = CHAT_FAILED;
    return S_OK;
}

HANDLER(on_cleared, ICoreWebView2ClearBrowsingDataCompletedHandler, (ICoreWebView2ClearBrowsingDataCompletedHandler *self, HRESULT hr),
        { 0xe9710a06, 0x1d1d, 0x49b2, { 0x82, 0x34, 0x22, 0x6f, 0x35, 0x84, 0x6a, 0xe5 } }) {
    (void)self; (void)hr;
    if (g_page) ICoreWebView2_Navigate(g_page, CHAT_URL);
    return S_OK;
}

// ------------------------------------------------------------------------------- for host.blood

static wchar_t *widen_dir(const uint8_t *s, size_t n) {
    if (!s || n == 0 || n >= MAX_PATH || memchr(s, 0, n)) return NULL;
    wchar_t *w = calloc(MAX_PATH + 2, sizeof(wchar_t)); // two terminators, for SHFileOperation
    if (w && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)n, w, MAX_PATH) <= 0) { free(w); return NULL; }
    for (wchar_t *c = w; c && *c; c++) if (*c == L'/') *c = L'\\';
    return w;
}

// Opens Steam's chat, or loads it again. Its cookies are kept in `dir`. `rgb` is the colour behind it.
void vapor_chat_start(const uint8_t *dir, size_t dir_len, uint32_t rgb) {
    if (g_state == CHAT_LOADING || !vapor_main_window()) return;
    g_back = rgb;
    if (g_page) {
        g_state = CHAT_LOADING;
        ICoreWebView2_Navigate(g_page, CHAT_URL);
        return;
    }
    LPWSTR version = NULL;
    if (FAILED(GetAvailableCoreWebView2BrowserVersionString(NULL, &version)) || !version) { g_state = CHAT_NO_RUNTIME; return; }
    CoTaskMemFree(version);
    if (!g_frame) {
        WNDCLASSW wc = { .lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(NULL), .lpszClassName = L"VaporChat", .hCursor = LoadCursorW(NULL, IDC_ARROW) };
        RegisterClassW(&wc);
        g_frame = CreateWindowExW(0, wc.lpszClassName, L"Steam chat", WS_CHILD | WS_CLIPCHILDREN, 0, 0, 0, 0, vapor_main_window(), NULL, wc.hInstance, NULL);
    }
    wchar_t *w = widen_dir(dir, dir_len);
    g_state = CHAT_LOADING;
    if (!g_frame || !w || FAILED(CreateCoreWebView2EnvironmentWithOptions(NULL, w, NULL, &on_environment))) g_state = CHAT_FAILED;
    free(w);
}

int32_t vapor_chat_state(void) { return g_state; }

// Puts the chat this many points in from the window's edges, or hides it. While something of
// Vapor's lies over it, `asleep` lets clicks through to Vapor.
void vapor_chat_place(int32_t shown, int32_t asleep, int32_t left, int32_t top, int32_t right, int32_t bottom) {
    HWND main = vapor_main_window();
    if (!g_frame || !main) return;
    bool show = shown && !IsIconic(main);
    if (show) {
        RECT  in;
        float k = (float)GetDpiForWindow(main) / 96.0f;
        GetClientRect(main, &in);
        // A pixel wider than the hole, so that nothing behind the window shows at its edge.
        RECT at = { lroundf((float)left * k) - 1, lroundf((float)top * k) - 1,
                    in.right - lroundf((float)right * k), in.bottom - lroundf((float)bottom * k) };
        if (at.right < at.left) at.right = at.left;
        if (at.bottom < at.top) at.bottom = at.top;
        if (!EqualRect(&at, &g_at)) {
            g_at = at;
            MoveWindow(g_frame, at.left, at.top, at.right - at.left, at.bottom - at.top, FALSE);
            apply_place();
        }
        if (IsWindowEnabled(g_frame) == (asleep != 0)) {
            if (asleep) SetFocus(main);
            EnableWindow(g_frame, !asleep);
        }
    }
    if (show != g_shown) {
        g_shown = show;
        if (!show && GetFocus() != main && GetForegroundWindow() == main) SetFocus(main);
        ShowWindow(g_frame, show ? SW_SHOWNA : SW_HIDE);
        apply_place();
    }
}

// Opens the chat with a friend, now or as soon as the page is ready.
void vapor_chat_friend(const uint8_t *id, size_t len) {
    if (len == 0 || len >= sizeof g_friend) return;
    for (size_t i = 0; i < len; i++) if (id[i] < '0' || id[i] > '9') return;
    memcpy(g_friend, id, len);
    g_friend[len] = 0;
    open_friend();
    if (g_ctl && g_shown && IsWindowEnabled(g_frame) && GetForegroundWindow() == vapor_main_window())
        ICoreWebView2Controller_MoveFocus(g_ctl, COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
}

// Shows or hides Steam's own list, which is where its group chats are.
void vapor_chat_groups(int32_t on) {
    if (g_groups == (on != 0)) return;
    g_groups = on != 0;
    show_groups();
}

// Copies the page's title when it has changed since `turn`, and updates `turn`.
uint64_t vapor_chat_title(uint32_t *turn, uint8_t *out, size_t cap) {
    size_t n = strlen(g_title);
    if (*turn == g_title_turn || n > cap) return 0;
    *turn = g_title_turn;
    memcpy(out, g_title, n);
    return n;
}

// Signs out of the chat by deleting everything it saved. `dir` is the folder given to vapor_chat_start.
void vapor_chat_forget(const uint8_t *dir, size_t dir_len) {
    g_friend[0] = 0;
    ICoreWebView2_13 *page = NULL;
    if (g_page && SUCCEEDED(ICoreWebView2_QueryInterface(g_page, &IID_PAGE13, (void **)&page))) {
        ICoreWebView2Profile  *profile = NULL;
        ICoreWebView2Profile2 *clear = NULL;
        if (SUCCEEDED(ICoreWebView2_13_get_Profile(page, &profile))) {
            if (SUCCEEDED(ICoreWebView2Profile_QueryInterface(profile, &IID_PROFILE2, (void **)&clear))) {
                g_state = CHAT_LOADING;
                ICoreWebView2Profile2_ClearBrowsingDataAll(clear, &on_cleared);
                ICoreWebView2Profile2_Release(clear);
            }
            ICoreWebView2Profile_Release(profile);
        }
        ICoreWebView2_13_Release(page);
        return;
    }
    wchar_t *w = widen_dir(dir, dir_len);
    // Only ever this one folder, whatever is passed in.
    size_t n = w ? wcslen(w) : 0, m = wcslen(L"\\Vapor\\steam-chat");
    if (n > m && _wcsicmp(w + n - m, L"\\Vapor\\steam-chat") == 0 && GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES) {
        SHFILEOPSTRUCTW op = { .wFunc = FO_DELETE, .pFrom = w, .fFlags = FOF_NO_UI };
        SHFileOperationW(&op);
    }
    free(w);
}

void vapor_chat_close(void) {
    if (g_ctl) ICoreWebView2Controller_Close(g_ctl);
    let_go();
    g_state = CHAT_OFF;
}

// The window moved, so the chat's own menus have to move with it.
void vapor_chat_moved(void) { if (g_ctl) ICoreWebView2Controller_NotifyParentWindowPositionChanged(g_ctl); }

// The window's inside size, in hundredths of a point.
void vapor_page_size(uint32_t *w, uint32_t *h) {
    RECT in = { 0 };
    HWND main = vapor_main_window();
    if (main) GetClientRect(main, &in);
    float k = main ? 9600.0f / (float)GetDpiForWindow(main) : 0.0f;
    *w = (uint32_t)lroundf((float)in.right * k);
    *h = (uint32_t)lroundf((float)in.bottom * k);
}
