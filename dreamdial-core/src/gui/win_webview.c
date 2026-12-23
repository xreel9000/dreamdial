/* SPDX-License-Identifier: MPL-2.0 */
/* dreamdial-webview.exe: DreamDial's window on Windows 10 and 11, the page in
 * Microsoft's WebView2 (the engine of Edge, a part of Windows 11 and of nearly
 * every Windows 10; it doesn't need the Edge browser itself).
 *
 * Started by dreamdial-gui with, in the environment (other users could read
 * a command line):
 *   DREAMDIAL_URL        the page
 *   DREAMDIAL_VIEW_DIR   our folder for WebView2's own files
 *
 * Exit code 3 = WebView2 isn't on this PC, 4 = it is but wouldn't start; the
 * GUI then opens the user's web browser. When it's missing we say so first,
 * and offer Microsoft's installer. */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0501
#endif
#define COBJMACROS
#define CINTERFACE
#define UNICODE
#include <windows.h>
#include <initguid.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>
#include "WebView2.h"

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

enum { RUNTIME_MISSING = 3, RUNTIME_FAILED = 4 };
/* Microsoft's own short link to the small "Evergreen" installer */
#define GET_WEBVIEW2 L"https://go.microsoft.com/fwlink/p/?LinkId=2124703"

typedef HRESULT(STDAPICALLTYPE *create_fn)(PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions *,
                                           ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *);

static HWND g_win;
static ICoreWebView2Controller *g_ctl;
static ICoreWebView2 *g_view;
static WCHAR g_url[1024], g_dir[MAX_PATH];
static int g_exit;

/* ---- the callbacks: one COM object each, never freed. Every Invoke we use
 * takes two pointer-sized arguments. ---- */

typedef struct handler {
    const struct handler_vtbl *vtbl;
    const IID *iid;
    HRESULT (*fn)(void *a, void *b);
} handler;
struct handler_vtbl {
    HRESULT(STDMETHODCALLTYPE *query)(handler *, REFIID, void **);
    ULONG(STDMETHODCALLTYPE *add_ref)(handler *);
    ULONG(STDMETHODCALLTYPE *release)(handler *);
    HRESULT(STDMETHODCALLTYPE *invoke)(handler *, void *, void *);
};

static HRESULT STDMETHODCALLTYPE h_query(handler *h, REFIID id, void **out)
{
    if (IsEqualIID(id, &IID_IUnknown) || IsEqualIID(id, h->iid)) {
        *out = h;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE h_ref(handler *h) { (void)h; return 1; }
static HRESULT STDMETHODCALLTYPE h_invoke(handler *h, void *a, void *b) { return h->fn(a, b); }
static const struct handler_vtbl VTBL = {h_query, h_ref, h_ref, h_invoke};
#define HANDLER(name, IFACE, func) static handler name = {&VTBL, &IID_##IFACE, func}
#define AS(IFACE, name) ((IFACE *)(void *)&name)

static void fail(const char *what, HRESULT hr)
{
    fprintf(stderr, "dreamdial-webview: %s: 0x%08lX\n", what, (unsigned long)hr);
    g_exit = RUNTIME_FAILED;
    PostMessageW(g_win, WM_CLOSE, 0, 0);
}

/* ---- the page's wishes ---- */

/* links that ask for a new window go to the user's browser */
static HRESULT on_new_window(void *sender, void *p)
{
    ICoreWebView2NewWindowRequestedEventArgs *a = p;
    LPWSTR uri = NULL;
    (void)sender;
    ICoreWebView2NewWindowRequestedEventArgs_put_Handled(a, TRUE);
    if (SUCCEEDED(ICoreWebView2NewWindowRequestedEventArgs_get_Uri(a, &uri)) && uri) {
        if (!_wcsnicmp(uri, L"http://", 7) || !_wcsnicmp(uri, L"https://", 8))
            ShellExecuteW(g_win, L"open", uri, NULL, NULL, SW_SHOWNORMAL);
        CoTaskMemFree(uri);
    }
    return S_OK;
}

static HRESULT on_title(void *sender, void *args)
{
    LPWSTR t = NULL;
    (void)args;
    if (SUCCEEDED(ICoreWebView2_get_DocumentTitle((ICoreWebView2 *)sender, &t)) && t) {
        SetWindowTextW(g_win, *t ? t : L"DreamDial");
        CoTaskMemFree(t);
    }
    return S_OK;
}

static HRESULT on_close(void *sender, void *args)
{
    (void)sender;
    (void)args;
    PostMessageW(g_win, WM_CLOSE, 0, 0);
    return S_OK;
}

/* the page's process died: bring the page back; the whole engine: give up,
 * the web browser takes over */
static HRESULT on_crashed(void *sender, void *p)
{
    COREWEBVIEW2_PROCESS_FAILED_KIND kind = 0;
    ICoreWebView2ProcessFailedEventArgs_get_ProcessFailedKind((ICoreWebView2ProcessFailedEventArgs *)p, &kind);
    if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED)
        fail("WebView2 stopped", E_FAIL);
    else if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED)
        ICoreWebView2_Reload((ICoreWebView2 *)sender);
    return S_OK;
}

/* no browser right-click menu (Back, Reload...), except to copy/paste text */
static HRESULT on_menu(void *sender, void *p)
{
    ICoreWebView2ContextMenuRequestedEventArgs *a = p;
    ICoreWebView2ContextMenuTarget *t = NULL;
    BOOL edit = FALSE, sel = FALSE;
    (void)sender;
    if (SUCCEEDED(ICoreWebView2ContextMenuRequestedEventArgs_get_ContextMenuTarget(a, &t)) && t) {
        ICoreWebView2ContextMenuTarget_get_IsEditable(t, &edit);
        ICoreWebView2ContextMenuTarget_get_HasSelection(t, &sel);
        ICoreWebView2ContextMenuTarget_Release(t);
    }
    if (!edit && !sel)
        ICoreWebView2ContextMenuRequestedEventArgs_put_Handled(a, TRUE);
    return S_OK;
}

HANDLER(h_new_window, ICoreWebView2NewWindowRequestedEventHandler, on_new_window);
HANDLER(h_title, ICoreWebView2DocumentTitleChangedEventHandler, on_title);
HANDLER(h_close, ICoreWebView2WindowCloseRequestedEventHandler, on_close);
HANDLER(h_crashed, ICoreWebView2ProcessFailedEventHandler, on_crashed);
HANDLER(h_menu, ICoreWebView2ContextMenuRequestedEventHandler, on_menu);

/* ---- starting up: the environment, then the view in our window ---- */

static void fit(void)
{
    RECT r;
    if (g_ctl && GetClientRect(g_win, &r))
        ICoreWebView2Controller_put_Bounds(g_ctl, r);
}

static HRESULT on_view(void *result, void *p)
{
    HRESULT hr = (HRESULT)(LONG_PTR)result;
    ICoreWebView2Settings *set = NULL;
    ICoreWebView2_11 *v11 = NULL;
    EventRegistrationToken tok;
    if (FAILED(hr) || !p) {
        fail("no view", hr);
        return S_OK;
    }
    g_ctl = p;
    ICoreWebView2Controller_AddRef(g_ctl);
    if (FAILED(hr = ICoreWebView2Controller_get_CoreWebView2(g_ctl, &g_view)) || !g_view) {
        fail("no page", hr);
        return S_OK;
    }
    if (SUCCEEDED(ICoreWebView2_get_Settings(g_view, &set)) && set) {
        ICoreWebView2Settings3 *set3 = NULL;
        ICoreWebView2Settings_put_AreDevToolsEnabled(set, FALSE);
        ICoreWebView2Settings_put_IsStatusBarEnabled(set, FALSE);
        /* F5, Ctrl+P, Ctrl+F...; copy and paste keep working */
        if (SUCCEEDED(ICoreWebView2Settings_QueryInterface(set, &IID_ICoreWebView2Settings3, (void **)&set3))) {
            ICoreWebView2Settings3_put_AreBrowserAcceleratorKeysEnabled(set3, FALSE);
            ICoreWebView2Settings3_Release(set3);
        }
        ICoreWebView2Settings_Release(set);
    }
    ICoreWebView2_add_NewWindowRequested(g_view, AS(ICoreWebView2NewWindowRequestedEventHandler, h_new_window), &tok);
    ICoreWebView2_add_DocumentTitleChanged(g_view, AS(ICoreWebView2DocumentTitleChangedEventHandler, h_title), &tok);
    ICoreWebView2_add_WindowCloseRequested(g_view, AS(ICoreWebView2WindowCloseRequestedEventHandler, h_close), &tok);
    ICoreWebView2_add_ProcessFailed(g_view, AS(ICoreWebView2ProcessFailedEventHandler, h_crashed), &tok);
    if (SUCCEEDED(ICoreWebView2_QueryInterface(g_view, &IID_ICoreWebView2_11, (void **)&v11))) {
        ICoreWebView2_11_add_ContextMenuRequested(v11, AS(ICoreWebView2ContextMenuRequestedEventHandler, h_menu), &tok);
        ICoreWebView2_11_Release(v11);
    }
    fit();
    if (FAILED(hr = ICoreWebView2_Navigate(g_view, g_url)))
        fail("can't open the page", hr);
    else
        ICoreWebView2Controller_MoveFocus(g_ctl, COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    return S_OK;
}
HANDLER(h_view, ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, on_view);

static HRESULT on_env(void *result, void *p)
{
    HRESULT hr = (HRESULT)(LONG_PTR)result;
    if (SUCCEEDED(hr) && p)
        hr = ICoreWebView2Environment_CreateCoreWebView2Controller(
            (ICoreWebView2Environment *)p, g_win, AS(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, h_view));
    if (FAILED(hr) || !p)
        fail("WebView2 didn't start", hr);
    return S_OK;
}
HANDLER(h_env, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler, on_env);

/* ---- the window ---- */

static LRESULT CALLBACK win_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE:
        if (g_ctl)
            ICoreWebView2Controller_put_IsVisible(g_ctl, wp != SIZE_MINIMIZED);
        fit();
        return 0;
    case WM_MOVE:
        if (g_ctl)
            ICoreWebView2Controller_NotifyParentWindowPositionChanged(g_ctl);
        break;
    case WM_SETFOCUS:
        if (g_ctl)
            ICoreWebView2Controller_MoveFocus(g_ctl, COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        return 0;
    case WM_DPICHANGED: {       /* moved to a screen with another scale */
        const RECT *r = (const RECT *)lp;
        SetWindowPos(h, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_DESTROY:
        if (g_ctl)
            ICoreWebView2Controller_Close(g_ctl);
        g_ctl = NULL;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* sharp text on scaled screens; the functions are too new to link to */
static int use_dpi(void)
{
    HMODULE u = GetModuleHandleW(L"user32.dll");
    typedef BOOL(WINAPI *ctx_fn)(HANDLE);
    ctx_fn ctx = (ctx_fn)(void (*)(void))GetProcAddress(u, "SetProcessDpiAwarenessContext");
    typedef BOOL(WINAPI *old_fn)(void);
    old_fn old = (old_fn)(void (*)(void))GetProcAddress(u, "SetProcessDPIAware");
    HDC dc;
    int dpi;
    if (!ctx || !ctx((HANDLE)(LONG_PTR)-4))     /* per monitor, version 2 */
        if (old)
            old();
    dc = GetDC(NULL);
    dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc)
        ReleaseDC(NULL, dc);
    return dpi < 96 ? 96 : dpi;
}

/* Windows 10 or later, asked of the system itself (GetVersionEx pretends) */
static int is_win10(void)
{
    typedef LONG(WINAPI *ver_fn)(OSVERSIONINFOW *);
    ver_fn f = (ver_fn)(void (*)(void))GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    OSVERSIONINFOW v;
    memset(&v, 0, sizeof v);
    v.dwOSVersionInfoSize = sizeof v;
    return f && f(&v) == 0 && v.dwMajorVersion >= 10;
}

/* Says that it's missing, once: "No" is remembered in our folder. */
static void tell_missing(void)
{
    WCHAR mark[MAX_PATH + 20];
    HANDLE f;
    if (!is_win10())            /* there's none for older Windows */
        return;
    _snwprintf(mark, MAX_PATH + 19, L"%ls\\dont-ask-webview2", g_dir);
    mark[MAX_PATH + 19] = 0;
    if (g_dir[0] && GetFileAttributesW(mark) != INVALID_FILE_ATTRIBUTES)
        return;
    if (MessageBoxW(NULL,
                    L"DreamDial's own window needs Microsoft WebView2, which isn't on this PC.\n\n"
                    L"Download it from Microsoft? It's free. When it's installed, start DreamDial again.\n\n"
                    L"Either way, DreamDial opens in your web browser for now and works the same. "
                    L"If you choose No, you won't be asked again.",
                    L"DreamDial", MB_YESNO | MB_ICONINFORMATION | MB_SETFOREGROUND) == IDYES) {
        ShellExecuteW(NULL, L"open", GET_WEBVIEW2, NULL, NULL, SW_SHOWNORMAL);
    } else if (g_dir[0] && (f = CreateFileW(mark, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL)) != INVALID_HANDLE_VALUE) {
        CloseHandle(f);
    }
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdline, int show)
{
    WCHAR dll[MAX_PATH + 24], *slash;
    HMODULE lib;
    create_fn create;
    WNDCLASSEXW wc;
    HRESULT hr;
    MSG m;
    RECT wa;
    int dpi, w, h;
    DWORD n;
    (void)prev;
    (void)cmdline;
    n = GetEnvironmentVariableW(L"DREAMDIAL_URL", g_url, sizeof g_url / sizeof *g_url);
    if (!n || n >= sizeof g_url / sizeof *g_url) {
        MessageBoxW(NULL, L"This is DreamDial's window. Start DreamDial.exe instead.", L"DreamDial",
                    MB_OK | MB_ICONINFORMATION);
        return 2;
    }
    n = GetEnvironmentVariableW(L"DREAMDIAL_VIEW_DIR", g_dir, MAX_PATH);
    if (!n || n >= MAX_PATH)
        g_dir[0] = 0;
    else
        CreateDirectoryW(g_dir, NULL);
    /* the page's address has the password for this session: not for WebView2's processes */
    SetEnvironmentVariableW(L"DREAMDIAL_URL", NULL);
    dpi = use_dpi();

    /* the loader next to us, by its full path (never one from another folder) */
    n = GetModuleFileNameW(NULL, dll, MAX_PATH);
    if (!n || n >= MAX_PATH || !(slash = wcsrchr(dll, L'\\')))
        return RUNTIME_FAILED;
    wcscpy(slash + 1, L"WebView2Loader.dll");
    if (!(lib = LoadLibraryW(dll))) {
        fprintf(stderr, "dreamdial-webview: WebView2Loader.dll: error %lu\n", (unsigned long)GetLastError());
        return RUNTIME_FAILED;
    }
    create = (create_fn)(void (*)(void))GetProcAddress(lib, "CreateCoreWebView2EnvironmentWithOptions");
    if (!create)
        return RUNTIME_FAILED;
    if (FAILED(CoInitializeEx(NULL, COINIT_APARTMENTTHREADED)))
        return RUNTIME_FAILED;

    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = win_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(0xec, 0xe9, 0xe2));
    wc.hIcon = LoadIcon(inst, MAKEINTRESOURCE(1));
    wc.hIconSm = (HICON)LoadImage(inst, MAKEINTRESOURCE(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                  GetSystemMetrics(SM_CYSMICON), 0);
    wc.lpszClassName = L"DreamDialWebView";
    if (!RegisterClassExW(&wc))
        return RUNTIME_FAILED;
    w = MulDiv(1000, dpi, 96);
    h = MulDiv(700, dpi, 96);
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0)) {
        if (w > (wa.right - wa.left) * 9 / 10)
            w = (wa.right - wa.left) * 86 / 100;    /* 800x600: leave some desktop around it */
        if (h > (wa.bottom - wa.top) * 9 / 10)
            h = (wa.bottom - wa.top) * 9 / 10;
    }
    g_win = CreateWindowExW(0, wc.lpszClassName, L"DreamDial", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT,
                            CW_USEDEFAULT, w, h, NULL, NULL, inst, NULL);
    if (!g_win)
        return RUNTIME_FAILED;
    hr = create(NULL, g_dir[0] ? g_dir : NULL, NULL,
                AS(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler, h_env));
    if (hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) {       /* its answer for "not on this PC" */
        tell_missing();
        return RUNTIME_MISSING;
    }
    if (FAILED(hr))
        return RUNTIME_FAILED;
    ShowWindow(g_win, show == SW_HIDE ? SW_SHOWNORMAL : show);
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return g_exit;
}
