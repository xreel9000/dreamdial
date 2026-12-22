/* SPDX-License-Identifier: MPL-2.0 */
/* dreamdial-window.exe: DreamDial's window on Windows (XP and up).
 *
 *   dreamdial-window.exe BROWSER.EXE [browser options...]
 *
 * A plain Windows window - the system's own title bar and borders (Luna on
 * XP) - with the bundled browser's app window inside it. The browser is
 * started off-screen, its window is found, stripped of its frame (Supermium
 * draws a Windows 10-style one) and made our child. Closing our window closes
 * the browser; when the browser ends, so do we, with its exit code (the GUI
 * falls back to a web browser if that is an early failure).
 *
 * If the browser's window never shows up, it is moved back on screen and left
 * as it is. */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0501
#endif
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FIND_TIMEOUT_MS 30000
#define WM_APP_FOUND (WM_APP + 1)
#define EDGE 3

static HWND g_host, g_child;
static RECT g_inset;                    /* Supermium's own title strip and edges around the page */
static PROCESS_INFORMATION g_pi;
static DWORD g_child_thread;

/* one Windows command-line argument, quoted the way CommandLineToArgvW reads it */
static void add_arg(char *cmd, size_t cap, const char *a)
{
    size_t n = strlen(cmd), bs = 0;
    const char *p;
    int quote = !a[0] || strpbrk(a, " \t\"") != NULL;
    if (n && n + 1 < cap)
        cmd[n++] = ' ';
    if (quote && n + 1 < cap)
        cmd[n++] = '"';
    for (p = a; *p && n + 4 < cap; p++) {
        if (*p == '\\') {
            bs++;
        } else {
            if (*p == '"') {
                while (bs-- && n + 2 < cap)
                    cmd[n++] = '\\';
                cmd[n++] = '\\';
            }
            bs = 0;
        }
        cmd[n++] = *p;
    }
    if (quote) {
        while (bs-- && n + 2 < cap)
            cmd[n++] = '\\';
        if (n + 1 < cap)
            cmd[n++] = '"';
    }
    cmd[n] = 0;
}

static void fit_child(void)
{
    RECT r;
    if (!g_child)
        return;
    GetClientRect(g_host, &r);
    /* the page fills our window; whatever Supermium draws around it (its
     * Windows 10-style title strip) lands outside and is clipped away */
    /* EDGE more on the sides and bottom: Supermium's own thin border */
    MoveWindow(g_child, -g_inset.left - EDGE, -g_inset.top, r.right + g_inset.left + g_inset.right + 2 * EDGE,
               r.bottom + g_inset.top + g_inset.bottom + EDGE, TRUE);
}

static BOOL CALLBACK page_cb(HWND h, LPARAM lp)
{
    char cls[64];
    if (GetClassNameA(h, cls, sizeof cls) && strcmp(cls, "Chrome_RenderWidgetHostHWND") == 0 && IsWindowVisible(h)) {
        *(HWND *)lp = h;
        return FALSE;
    }
    return TRUE;
}

/* where the page sits inside Supermium's window: 1 = measured (and changed) */
static int measure_inset(void)
{
    HWND page = NULL;
    RECT pr, cr;
    POINT tl = {0, 0}, br;
    RECT in;
    if (!g_child)
        return 0;
    EnumChildWindows(g_child, page_cb, (LPARAM)&page);
    if (!page || !GetWindowRect(page, &pr) || !GetClientRect(g_child, &cr))
        return 0;
    ClientToScreen(g_child, &tl);
    br.x = tl.x + cr.right;
    br.y = tl.y + cr.bottom;
    in.left = pr.left - tl.x;
    in.top = pr.top - tl.y;
    in.right = br.x - pr.right;
    in.bottom = br.y - pr.bottom;
    if (in.left < 0 || in.top < 0 || in.right < 0 || in.bottom < 0 || in.top > 200 || in.left > 50 ||
        in.right > 50 || in.bottom > 50)
        return 0;       /* not a sensible frame: leave it alone */
    if (memcmp(&in, &g_inset, sizeof in) == 0)
        return 0;
    g_inset = in;
    return 1;
}

typedef struct {
    DWORD pid;
    HWND found;
} find_t;

static BOOL CALLBACK find_cb(HWND h, LPARAM lp)
{
    find_t *f = (find_t *)lp;
    DWORD pid = 0;
    char cls[64];
    GetWindowThreadProcessId(h, &pid);
    if (pid != f->pid || !IsWindowVisible(h) || GetWindow(h, GW_OWNER))
        return TRUE;
    if (!GetClassNameA(h, cls, sizeof cls) || strncmp(cls, "Chrome_WidgetWin_", 17) != 0)
        return TRUE;
    f->found = h;
    return FALSE;
}

/* the browser's app window: wait for it, then make it ours */
static DWORD WINAPI finder(void *arg)
{
    DWORD start = GetTickCount();
    find_t f;
    (void)arg;
    f.pid = g_pi.dwProcessId;
    for (;;) {
        f.found = NULL;
        EnumWindows(find_cb, (LPARAM)&f);
        if (f.found) {
            PostMessage(g_host, WM_APP_FOUND, 0, (LPARAM)f.found);
            return 0;
        }
        if (WaitForSingleObject(g_pi.hProcess, 100) == WAIT_OBJECT_0 || GetTickCount() - start > FIND_TIMEOUT_MS) {
            PostMessage(g_host, WM_APP_FOUND, 0, 0);
            return 0;
        }
    }
}

static void adopt(HWND h)
{
    LONG style, ex;
    if (!h)             /* never showed up (or it quit): nothing to hold */
        return;
    g_child = h;
    g_child_thread = GetWindowThreadProcessId(h, NULL);
    style = GetWindowLong(h, GWL_STYLE);
    style &= ~(LONG)(WS_POPUP | WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX |
                     WS_BORDER | WS_DLGFRAME);
    style |= WS_CHILD | WS_VISIBLE;
    ex = GetWindowLong(h, GWL_EXSTYLE);
    ex &= ~(LONG)(WS_EX_APPWINDOW | WS_EX_WINDOWEDGE | WS_EX_DLGMODALFRAME | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE);
    SetWindowLong(h, GWL_STYLE, style);
    SetWindowLong(h, GWL_EXSTYLE, ex);
    SetParent(h, g_host);
    SetWindowPos(h, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    fit_child();
    SetTimer(g_host, 1, 250, NULL);     /* the page window appears a bit later */
    AttachThreadInput(GetCurrentThreadId(), g_child_thread, TRUE);
    SetFocus(h);
}

static LRESULT CALLBACK host_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_APP_FOUND:
        adopt((HWND)lp);
        ShowWindow(h, SW_SHOW);
        SetForegroundWindow(h);
        return 0;
    case WM_SIZE:
        fit_child();
        return 0;
    case WM_TIMER: {
        static int ticks;
        if (measure_inset())
            fit_child();
        if (++ticks >= 40) {            /* 10 s: settled */
            KillTimer(h, 1);
            ticks = 0;
        }
        return 0;
    }
    case WM_SETFOCUS:
        if (g_child)
            SetFocus(g_child);
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp) != WA_INACTIVE && g_child)
            SetFocus(g_child);
        break;
    case WM_CLOSE:
        if (g_child && IsWindow(g_child)) {
            PostMessage(g_child, WM_CLOSE, 0, 0);   /* the browser quits; we follow */
            return 0;
        }
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(h, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdline, int show)
{
    static char cmd[32768];
    WNDCLASSEXA wc;
    STARTUPINFOA si;
    MSG m;
    DWORD code = 1;
    int i, w = 1000, hgt = 700;
    RECT wa;
    (void)prev;
    (void)cmdline;
    if (__argc < 2) {
        MessageBoxA(NULL, "dreamdial-window.exe is started by DreamDial.", "DreamDial", MB_OK | MB_ICONINFORMATION);
        return 2;
    }
    cmd[0] = 0;
    for (i = 1; i < __argc; i++)
        add_arg(cmd, sizeof cmd, __argv[i]);
    add_arg(cmd, sizeof cmd, "--window-position=-32000,-32000");   /* hidden until we hold it */

    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = host_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(0xec, 0xe9, 0xe2));
    wc.hIcon = LoadIcon(inst, MAKEINTRESOURCE(1));
    wc.hIconSm = (HICON)LoadImage(inst, MAKEINTRESOURCE(1), IMAGE_ICON, 16, 16, 0);
    wc.lpszClassName = "DreamDialWindow";
    if (!RegisterClassExA(&wc))
        return 1;
    if (SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0)) {
        if (w > (wa.right - wa.left) * 9 / 10)
            w = (wa.right - wa.left) * 9 / 10;
        if (hgt > (wa.bottom - wa.top) * 9 / 10)
            hgt = (wa.bottom - wa.top) * 9 / 10;
    }
    g_host = CreateWindowExA(0, wc.lpszClassName, "DreamDial", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT,
                             CW_USEDEFAULT, w, hgt, NULL, NULL, inst, NULL);
    if (!g_host)
        return 1;
    (void)show;

    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    if (!CreateProcessA(__argv[1], cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &g_pi))
        return 1;               /* (exit code != 0 right away: the GUI opens a web browser) */
    CloseHandle(CreateThread(NULL, 0, finder, NULL, 0, NULL));

    /* until the browser ends, or our window is gone */
    for (;;) {
        DWORD r = MsgWaitForMultipleObjects(1, &g_pi.hProcess, FALSE, INFINITE, QS_ALLINPUT);
        if (r == WAIT_OBJECT_0) {
            GetExitCodeProcess(g_pi.hProcess, &code);
            break;
        }
        while (PeekMessage(&m, NULL, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) {
                GetExitCodeProcess(g_pi.hProcess, &code);
                goto done;
            }
            TranslateMessage(&m);
            DispatchMessage(&m);
        }
        if (g_child && !IsWindow(g_child)) {    /* the browser closed its window */
            if (WaitForSingleObject(g_pi.hProcess, 5000) == WAIT_OBJECT_0)
                GetExitCodeProcess(g_pi.hProcess, &code);
            else
                code = 0;
            break;
        }
    }
    DestroyWindow(g_host);
done:
    CloseHandle(g_pi.hThread);
    CloseHandle(g_pi.hProcess);
    return (int)code;
}
