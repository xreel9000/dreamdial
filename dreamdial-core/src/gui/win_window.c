/* SPDX-License-Identifier: MPL-2.0 */
/* dreamdial-window.exe: DreamDial's window on Windows (XP and up).
 *
 *   dreamdial-window.exe BROWSER.EXE [browser options...]
 *
 * A plain Windows window - the system's own title bar and borders (Luna on
 * XP) - with the bundled browser's app window inside it. Our window shows
 * "Starting DreamDial..." right away. The browser is started off-screen, its
 * window is found, stripped of its frame (Supermium draws a Windows 10-style
 * one) and made our child. Closing our window closes the browser; when the
 * browser ends, so do we, with its exit code.
 *
 * Supermium doesn't always start at the first try: if it quits or hangs
 * without showing a window, it is ended and started once more. Exit code 5 =
 * no window after that either (the GUI opens the legacy window). */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0501
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "win_icon.h"

#define TRY_MS 15000                    /* per try; a cold start loads 230 MB from the disk first */
#define TRIES 2
#define EXIT_NO_WINDOW 5
#define CLASS "DreamDialWindow"
#define EDGE 3

static HWND g_host, g_child;
static RECT g_inset;                    /* Supermium's own title strip and edges around the page */
static PROCESS_INFORMATION g_pi;
static DWORD g_child_thread;
static char g_exe[3 * MAX_PATH];            /* the bundled browser */
static char g_cmd[32768];
static int g_try;
static DWORD g_try_at;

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

/* is this process our bundled browser (this folder's chrome.exe, no other one)? */
static int is_ours(DWORD pid)
{
    MODULEENTRY32 m;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
    int yes = 0;
    if (snap == INVALID_HANDLE_VALUE)
        return 0;
    m.dwSize = sizeof m;
    if (Module32First(snap, &m))            /* the first module is the program itself */
        yes = lstrcmpiA(m.szExePath, g_exe) == 0;
    CloseHandle(snap);
    return yes;
}

static BOOL CALLBACK find_cb(HWND h, LPARAM lp)
{
    DWORD pid = 0;
    RECT r;
    char cls[64];
    if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER) || !GetClassNameA(h, cls, sizeof cls) ||
        strncmp(cls, "Chrome_WidgetWin_", 17) != 0)
        return TRUE;
    GetWindowThreadProcessId(h, &pid);
    /* not always the process we started: it can hand over to one that already runs */
    if (pid != g_pi.dwProcessId && (!is_ours(pid) || !GetWindowRect(h, &r) || r.left > -10000))
        return TRUE;
    *(HWND *)lp = h;
    return FALSE;
}

static BOOL CALLBACK other_cb(HWND h, LPARAM lp)
{
    char cls[64];
    if (h != g_host && GetClassNameA(h, cls, sizeof cls) && !strcmp(cls, CLASS))
        *(int *)lp = 1;
    return TRUE;
}

/* End browser processes left behind (a hung one would swallow the next start).
 * Not while a second DreamDial window is open: they share the browser. */
static void end_leftovers(void)
{
    PROCESSENTRY32 p;
    HANDLE snap, h;
    int other = 0;
    const char *name = strrchr(g_exe, '\\');
    name = name ? name + 1 : g_exe;
    EnumWindows(other_cb, (LPARAM)&other);
    if (other || (snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)) == INVALID_HANDLE_VALUE)
        return;
    p.dwSize = sizeof p;
    if (Process32First(snap, &p))
        do {
            if (lstrcmpiA(p.szExeFile, name) || !is_ours(p.th32ProcessID))
                continue;
            if ((h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, p.th32ProcessID)) != NULL) {
                TerminateProcess(h, 1);
                WaitForSingleObject(h, 2000);
                CloseHandle(h);
            }
        } while (Process32Next(snap, &p));
    CloseHandle(snap);
}

static int start_browser(void)
{
    STARTUPINFOA si;
    static char cmd[sizeof g_cmd];          /* CreateProcess may write in it */
    if (g_pi.hProcess) {
        CloseHandle(g_pi.hThread);
        CloseHandle(g_pi.hProcess);
    }
    memset(&g_pi, 0, sizeof g_pi);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    lstrcpynA(cmd, g_cmd, sizeof cmd);
    g_try++;
    g_try_at = GetTickCount();
    return CreateProcessA(g_exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &g_pi) != 0;
}

static void paint(HWND h)
{
    PAINTSTRUCT ps;
    RECT r;
    HDC dc = BeginPaint(h, &ps);
    if (!g_child) {
        GetClientRect(h, &r);
        SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(0x50, 0x4a, 0x40));
        DrawTextA(dc, g_try > 1 ? "Still starting DreamDial (second try)..." : "Starting DreamDial...", -1, &r,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    EndPaint(h, &ps);
}

static void adopt(HWND h)
{
    LONG style, ex;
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
    case WM_PAINT:
        paint(h);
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
            static int asked;
            if (asked++)
                break;                  /* clicked again: it hangs, close without it */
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
    WNDCLASSEXA wc;
    MSG m;
    DWORD code = EXIT_NO_WINDOW;
    int i, w = 1000, hgt = 700, closed = 0;
    RECT wa;
    (void)prev;
    (void)cmdline;
    (void)show;
    if (__argc < 2) {
        MessageBoxA(NULL, "dreamdial-window.exe is started by DreamDial.", "DreamDial", MB_OK | MB_ICONINFORMATION);
        return 2;
    }
    if (!GetFullPathNameA(__argv[1], sizeof g_exe, g_exe, NULL))
        return 1;
    for (i = 1; i < __argc; i++)
        add_arg(g_cmd, sizeof g_cmd, __argv[i]);
    add_arg(g_cmd, sizeof g_cmd, "--window-position=-32000,-32000");   /* hidden until we hold it */

    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = host_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(0xec, 0xe9, 0xe2));
    wc.hIcon = win_icon(inst, GetSystemMetrics(SM_CXICON));
    wc.hIconSm = win_icon(inst, GetSystemMetrics(SM_CXSMICON));
    wc.lpszClassName = CLASS;
    wc.style = CS_HREDRAW | CS_VREDRAW;
    if (!RegisterClassExA(&wc))
        return 1;
    if (SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0)) {
        if (w > (wa.right - wa.left) * 9 / 10)
            w = (wa.right - wa.left) * 86 / 100;    /* 800x600: leave some desktop around it */
        if (hgt > (wa.bottom - wa.top) * 9 / 10)
            hgt = (wa.bottom - wa.top) * 9 / 10;
    }
    g_host = CreateWindowExA(0, wc.lpszClassName, "DreamDial", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT,
                             CW_USEDEFAULT, w, hgt, NULL, NULL, inst, NULL);
    if (!g_host)
        return 1;
    ShowWindow(g_host, SW_SHOWNORMAL);
    UpdateWindow(g_host);
    SetForegroundWindow(g_host);
    end_leftovers();
    if (!start_browser()) {
        DestroyWindow(g_host);
        return 1;               /* the GUI opens another window */
    }

    /* until the browser ends, or our window is gone */
    while (!closed) {
        int gone = WaitForSingleObject(g_pi.hProcess, 0) == WAIT_OBJECT_0;
        if (!g_child) {
            HWND f = NULL;
            EnumWindows(find_cb, (LPARAM)&f);
            if (f) {
                adopt(f);
            } else if ((gone && GetTickCount() - g_try_at > 3000) || GetTickCount() - g_try_at > TRY_MS) {
                end_leftovers();            /* it quit or hangs: once more, else give up */
                if (!gone)
                    TerminateProcess(g_pi.hProcess, 1);
                if (g_try >= TRIES || !start_browser()) {
                    DestroyWindow(g_host);
                    return EXIT_NO_WINDOW;
                }
                InvalidateRect(g_host, NULL, TRUE);
            }
        } else if (!IsWindow(g_child)) {    /* the browser closed its window */
            code = 0;
            if (WaitForSingleObject(g_pi.hProcess, 5000) == WAIT_OBJECT_0)
                GetExitCodeProcess(g_pi.hProcess, &code);
            break;
        }
        MsgWaitForMultipleObjects(0, NULL, FALSE, g_child ? 250 : 100, QS_ALLINPUT);
        while (PeekMessage(&m, NULL, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) {     /* closed while it was still starting */
                closed = 1;
                code = 0;
                break;
            }
            TranslateMessage(&m);
            DispatchMessage(&m);
        }
    }
    if (IsWindow(g_host))
        DestroyWindow(g_host);
    g_host = NULL;
    end_leftovers();                        /* one that didn't quit would spoil the next start */
    return (int)code;
}
