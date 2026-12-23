/* SPDX-License-Identifier: MPL-2.0 */
/* tone-test: plays the dial tone in several ways to find which one freezes a modem driver.
 * Writes tone-test.txt next to itself. Usage: tone-test.exe [COM4] [seconds per try]
 * Build: i686-w64-mingw32-gcc -O2 -Wall -mcrtdll=msvcrt-os -D_WIN32_WINNT=0x0501 -static -o tone-test.exe tone-test.c -lwinmm -lm */
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

typedef struct { const char *name; int poll_ms, ahead_ms, cts, reopen; } way;
static const way WAYS[] = {
    { "A: as DreamDial does it now",                 1, 500, 0, 0 },
    { "B: looks at the port less often",            20, 500, 0, 0 },
    { "C: less often, modem paces the sound (CTS)", 20, 500, 1, 0 },
    { "D: less often, only 150 ms sent ahead",      20, 150, 0, 0 },
    { "E: as now, port opened twice quickly (Auto)", 1, 500, 0, 1 },
};
#define NWAYS (int)(sizeof WAYS / sizeof WAYS[0])

static FILE *F;
static HANDLE H = INVALID_HANDLE_VALUE;
static OVERLAPPED W, R;
static int busy;
static BYTE wbuf[512];
static char port[64];

static void say(const char *f, ...)
{
    SYSTEMTIME t; char s[600]; va_list a;
    va_start(a, f); _vsnprintf(s, sizeof s - 1, f, a); va_end(a); s[sizeof s - 1] = 0;
    GetLocalTime(&t);
    printf("%s\n", s);
    if (F) { fprintf(F, "%02d:%02d:%02d.%03d %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, s); fflush(F); }
}

static void state(const char *when)
{
    COMSTAT st; DWORD e = 0, m = 0, t = GetTickCount(); BOOL a, b;
    memset(&st, 0, sizeof st);
    a = ClearCommError(H, &e, &st); b = GetCommModemStatus(H, &m);
    say("    port %s: errors %lx, waiting in %lu out %lu, CTS %d DSR %d carrier %d, ok %d/%d, took %lu ms", when, e, st.cbInQue,
        st.cbOutQue, !!(m & MS_CTS_ON), !!(m & MS_DSR_ON), !!(m & MS_RLSD_ON), a, b, GetTickCount() - t);
}

static int port_open(int cts)
{
    DCB d; COMMTIMEOUTS to; DWORD t = GetTickCount();
    H = CreateFileA(port, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (H == INVALID_HANDLE_VALUE) { say("    can't open the port: error %lu (%lu ms)", GetLastError(), GetTickCount() - t); return 0; }
    SetupComm(H, 4096, 4096);
    memset(&d, 0, sizeof d); d.DCBlength = sizeof d; GetCommState(H, &d);
    d.BaudRate = 115200; d.fBinary = 1; d.fParity = 0; d.ByteSize = 8; d.Parity = NOPARITY; d.StopBits = ONESTOPBIT;
    d.fOutxCtsFlow = cts; d.fOutxDsrFlow = 0; d.fDsrSensitivity = 0; d.fOutX = d.fInX = 0; d.fNull = 0; d.fAbortOnError = 0;
    d.fDtrControl = DTR_CONTROL_ENABLE; d.fRtsControl = RTS_CONTROL_ENABLE;
    if (!SetCommState(H, &d)) say("    port settings refused: error %lu", GetLastError());
    memset(&to, 0, sizeof to); to.ReadIntervalTimeout = MAXDWORD; SetCommTimeouts(H, &to);
    PurgeComm(H, PURGE_RXCLEAR | PURGE_TXCLEAR | PURGE_RXABORT | PURGE_TXABORT);
    busy = 0;
    if (GetTickCount() - t > 1000) say("    opening took %lu ms", GetTickCount() - t);
    return 1;
}

static void port_close(void)
{
    DWORD t = GetTickCount(), d;
    if (H == INVALID_HANDLE_VALUE) return;
    if (busy) { if (WaitForSingleObject(W.hEvent, 2000)) CancelIo(H); GetOverlappedResult(H, &W, &d, TRUE); busy = 0; }
    CloseHandle(H); H = INVALID_HANDLE_VALUE;
    if (GetTickCount() - t > 1000) say("    closing took %lu ms", GetTickCount() - t);
}

/* 1 = free for the next write */
static int done(void)
{
    DWORD d;
    if (busy && (GetOverlappedResult(H, &W, &d, FALSE) || GetLastError() != ERROR_IO_INCOMPLETE)) busy = 0;
    return !busy;
}

static int put(const void *p, int n)
{
    DWORD d;
    memcpy(wbuf, p, n); ResetEvent(W.hEvent);
    if (WriteFile(H, wbuf, n, &d, &W)) return 1;
    if (GetLastError() != ERROR_IO_PENDING) { say("    write refused: error %lu", GetLastError()); return 0; }
    busy = 1; return 1;
}

static int get(BYTE *p, int n)
{
    COMSTAT st; DWORD e, d = 0;
    if (!ClearCommError(H, &e, &st) || !st.cbInQue) return 0;
    if ((DWORD)n > st.cbInQue) n = st.cbInQue;
    ResetEvent(R.hEvent);
    if (!ReadFile(H, p, n, &d, &R) && (GetLastError() != ERROR_IO_PENDING || !GetOverlappedResult(H, &R, &d, TRUE))) return 0;
    return d;
}

/* 1 = the wanted answer, 0 = something else or nothing */
static int cmd(const char *c, const char *want, DWORD ms)
{
    char line[64], got[512] = ""; int n = 0; DWORD t = GetTickCount();
    while (!done() && GetTickCount() - t < 3000) Sleep(10);
    if (busy) { say("    %s: the last write never finished", c); return 0; }
    sprintf(line, "%s\r", c);
    if (!put(line, (int)strlen(line))) return 0;
    while (GetTickCount() - t < ms) {
        int r = get((BYTE *)got + n, (int)sizeof got - 1 - n), i;
        for (i = n; i < n + r; i++) if (!got[i]) got[i] = '?';
        n += r; got[n] = 0;
        if (strstr(got, want)) return 1;
        if (strstr(got, "ERROR")) { say("    %s -> ERROR", c); return 0; }
        if (n >= (int)sizeof got - 1) n = 0;
        Sleep(10);
    }
    say("    %s -> no answer in %lu ms", c, ms);
    return 0;
}

static int alive(void)
{
    int i;
    for (i = 0; i < 3; i++) if (cmd("AT", "OK", 2000)) return 1;
    return 0;
}

/* seconds of dial tone played; *froze = why it ended early */
static double try_way(const way *w, int secs, const char **froze)
{
    BYTE tone[8000], b[256]; int pos = 0, i, dle = 0, events[256] = { 0 }; char list[200] = "";
    DWORD t0, now, until, wrote, last_in, longest = 0;
    *froze = NULL;
    for (i = 0; i < 8000; i++) {
        int v = (int)floor(14.0 * (sin(2 * 3.14159265358979 * 350 * i / 8000) + sin(2 * 3.14159265358979 * 440 * i / 8000)) + 0.5);
        tone[i] = (BYTE)(v == 16 ? 17 : v);
    }
    if (w->reopen) { if (!port_open(0)) { *froze = "can't open"; return 0; } cmd("AT", "OK", 2000); port_close(); }
    if (!port_open(w->cts)) { *froze = "can't open"; return 0; }
    if (!alive()) { *froze = "no answer to AT"; state("now"); return 0; }
    if (!cmd("ATZ", "OK", 5000) || (Sleep(1000), !cmd("ATE0", "OK", 5000)) || !cmd("AT+FCLASS=8", "OK", 10000) || !cmd("AT+VLS=1", "OK", 10000) ||
        !cmd("AT+VSM=0,8000", "OK", 10000) || !cmd("AT+VTX", "CONNECT", 10000)) { *froze = "a command failed before the tone"; state("now"); return 0; }
    state("at the start");
    t0 = until = wrote = last_in = GetTickCount();
    for (;;) {
        now = GetTickCount();
        if (now - t0 > (DWORD)secs * 1000) break;
        if (done()) {
            if (now - wrote > longest) longest = now - wrote;
            wrote = now;
            if ((LONG)(until - now) < 0) until = now;
            if ((LONG)(until - now) < w->ahead_ms) {
                if (!put(tone + pos, 400)) { *froze = "write refused"; break; }
                pos = (pos + 400) % 8000; until += 50;
                continue;
            }
        } else if (now - wrote > 5000) { *froze = "a write never finished"; break; }
        i = get(b, sizeof b);
        if (i > 0) { int k; last_in = now; for (k = 0; k < i; k++) { if (dle) { events[b[k]]++; dle = 0; } else dle = b[k] == 16; } }
        Sleep(w->poll_ms);
    }
    now = GetTickCount();
    for (i = 0; i < 256; i++) if (events[i] && strlen(list) < 180) sprintf(list + strlen(list), " %c x%d", i > 32 && i < 127 ? i : '?', events[i]);
    say("    longest write %lu ms, modem reports:%s, last one %lu ms before the end", longest, list[0] ? list : " none", now - last_in);
    state(*froze ? "frozen" : "at the end");
    if (*froze) return (wrote - t0) / 1000.0;
    { static const BYTE end[2] = { 16, 3 }; DWORD t = GetTickCount(); while (!done() && GetTickCount() - t < 3000) Sleep(10); if (!busy) put(end, 2); }
    Sleep(700);
    if (!cmd("ATH", "OK", 5000)) *froze = "no answer after the tone";
    return (now - t0) / 1000.0;
}

int main(int argc, char **argv)
{
    char path[MAX_PATH], *p; int secs = argc > 2 ? atoi(argv[2]) : 20, round, i, ok[NWAYS] = { 0 }, bad[NWAYS] = { 0 };
    GetModuleFileNameA(NULL, path, sizeof path); path[sizeof path - 1] = 0;
    p = strrchr(path, '\\'); strcpy(p ? p + 1 : path, "tone-test.txt");
    if (!(F = fopen(path, "w"))) printf("Can't write %s: copy this program to the desktop first.\n", path);
    snprintf(port, sizeof port, "\\\\.\\%s", argc > 1 ? argv[1] : "COM4");
    W.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL); R.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    timeBeginPeriod(1);
    say("tone-test on %s, %d s per try. Close DreamDial first and leave the Dreamcast off.", port + 4, secs);
    for (round = 0; round < 2; round++)
        for (i = 0; i < NWAYS; i++) {
            const char *froze; double s; int k = round ? NWAYS - 1 - i : i;     /* second round backwards */
            say("%d/%d  %s", round * NWAYS + i + 1, 2 * NWAYS, WAYS[k].name);
            s = try_way(&WAYS[k], secs, &froze);
            if (froze) bad[k]++; else ok[k]++;
            say("    %s after %.1f s%s%s", froze ? "FROZE" : "fine", s, froze ? ": " : "", froze ? froze : "");
            port_close(); Sleep(3000);
            if (froze) {        /* a clean start for the next one */
                int a = port_open(0) && alive(); port_close();
                if (!a) {
                    say("    the modem is still stuck");
                    printf("\n>>> Unplug the modem, plug it back in, wait 10 seconds, then press Enter.\n"); getchar();
                    say("    replugged");
                } else say("    the modem came back by itself");
                Sleep(2000);
            }
        }
    say("Result:");
    for (i = 0; i < NWAYS; i++) say("  %d fine, %d froze   %s", ok[i], bad[i], WAYS[i].name);
    printf("\nDone. Copy tone-test.txt to the USB key. Press Enter to close.\n"); getchar();
    return 0;
}
