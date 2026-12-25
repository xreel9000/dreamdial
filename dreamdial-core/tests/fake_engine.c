/* SPDX-License-Identifier: MPL-2.0 */
/* fake_engine.c - a stand-in for dreamdial-core in tests/test_gui.py (Linux,
 * and Windows under Wine): prints "@@" status lines like the real engine and
 * stops on a "stop" line or the end of stdin.
 *
 * What it does comes from the file named in FAKE_ENGINE_MODE_FILE (one word):
 *   call   start, listen, take a call (speed, DNS lookup), wait for stop
 *   quake  the same, but the lookup is a game server nobody knows yet
 *   crash  start, listen, then really crash (a null write: SIGSEGV / 0xC0000005)
 *   fail   start, listen, log an ERROR line, then exit with code 2 (a problem
 *          the engine didn't explain to the display)
 *   error  report an error, then "stopped", exit 0 (like "No modem found")
 *   linger the same, but it only exits once told to stop (an engine slow to end)
 *   wait   start and listen; nobody calls
 *   repeat the same, and the modem reports one thing over and over
 *   speaker  like call, and writes call audio to --listen: 1 s of 1000s
 *          before the speed line, 2 s of 2000s after it (in real time)
 * Its command line goes to FAKE_ENGINE_ARGS (one argument per line), and
 * "got stop" is appended there when it is told to stop. */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
static void nap_ms(int ms) { Sleep((DWORD)ms); }
#else
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
static void nap_ms(int ms)
{
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}
#endif
static void nap(void) { nap_ms(200); }

/* the speaker pipe (--listen): open, n samples of v (100 ms at a time), close */
#ifdef _WIN32
typedef HANDLE spk_t;
static spk_t spk_open(const char *w) { return CreateFileA(w, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL); }
static int spk_ok(spk_t h) { return h != INVALID_HANDLE_VALUE; }
static int spk_put(spk_t h, const void *p, unsigned n) { DWORD d; return WriteFile(h, p, n, &d, NULL) ? 0 : -1; }
static void spk_close(spk_t h) { CloseHandle(h); }
#else
typedef int spk_t;
static spk_t spk_open(const char *w) { return open(w, O_WRONLY); }
static int spk_ok(spk_t fd) { return fd >= 0; }
static int spk_put(spk_t fd, const void *p, unsigned n) { return write(fd, p, n) < 0 ? -1 : 0; }
static void spk_close(spk_t fd) { close(fd); }
#endif

static void sound(spk_t h, int v, int n)
{
    short buf[800];
    int i;
    for (i = 0; i < 800; i++)
        buf[i] = (short)v;
    for (; n > 0; n -= 800) {
        if (spk_put(h, buf, sizeof buf) < 0)
            break;
        nap_ms(100);
    }
}

static void say(const char *line)
{
    printf("%s\n", line);
    fflush(stdout);
}

static void note(const char *text)
{
    FILE *f = fopen(getenv("FAKE_ENGINE_ARGS"), "a");
    if (f) {
        fprintf(f, "%s\n", text);
        fclose(f);
    }
}

int main(int argc, char **argv)
{
    char mode[32] = "", line[256];
    const char *listen = NULL;
    FILE *f;
    int i;
    if (!getenv("FAKE_ENGINE_ARGS") || !getenv("FAKE_ENGINE_MODE_FILE"))
        return 2;
    f = fopen(getenv("FAKE_ENGINE_ARGS"), "w");
    if (f) {
        for (i = 1; i < argc; i++)
            fprintf(f, "%s\n", argv[i]);
        fclose(f);
    }
    for (i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--listen"))
            listen = argv[i + 1];
    f = fopen(getenv("FAKE_ENGINE_MODE_FILE"), "r");
    if (f) {
        if (!fgets(mode, sizeof mode, f))
            mode[0] = 0;
        fclose(f);
    }
    mode[strcspn(mode, "\r\n ")] = 0;

    say("@@state starting");
    if (!strcmp(mode, "error") || !strcmp(mode, "linger")) {
        say("21:00:00 ERROR   No modem found.");          /* like advice_no_modem() */
        say("21:00:00 INFO    -> Plug in the modem, then press Start.");
        say("@@error No modem: Plug in the modem, then press Start.");
        say("@@state stopped");
        if (!strcmp(mode, "linger")) {
            char l[64];
            while (fgets(l, sizeof l, stdin) && strncmp(l, "stop", 4)) {
            }
        }
        return 0;
    }
    say("@@modem Fake Modem 56k");
    say("@@state listening");
    say("21:00:00 INFO    waiting for a call");
    if (!strcmp(mode, "repeat")) {
        say("21:00:01 INFO    Modem reports: dial tone detected");
        say("21:00:02 INFO    Modem reports: loop current interrupted");
        nap();
        say("21:00:04 INFO    Modem reports: loop current interrupted (x4)");
        nap();
        say("21:00:08 INFO    Modem reports: loop current interrupted (x12)");
        say("21:00:09 INFO    Modem reports: silence (x2)");
        say("21:00:10 INFO    a line after it");
    }
    if (!strcmp(mode, "wait") || !strcmp(mode, "repeat")) {
        char l[64];
        while (fgets(l, sizeof l, stdin) && strncmp(l, "stop", 4)) {
        }
        say("@@state stopped");
        return 0;
    }
    if (!strcmp(mode, "crash")) {
        volatile int *volatile nowhere = NULL;
        nap();
        fflush(stdout);
        *nowhere = 1;
        return 3;
    }
    if (!strcmp(mode, "fail")) {
        nap();
        say("21:00:01 ERROR   Network start-up failed");
        return 2;
    }
    nap();
    say("@@state answering");
    if (!strcmp(mode, "speaker") && listen) {   /* one stream: handshake, CONNECT, data */
        spk_t h = spk_open(listen);
        if (spk_ok(h)) {
            sound(h, 1000, 8000);
            nap_ms(300);
            say("@@speed 46667");
            nap_ms(300);
            sound(h, 2000, 16000);
            spk_close(h);
        }
    } else if (!strcmp(mode, "retrain") && listen) {   /* connected, a retrain, connected again */
        spk_t h = spk_open(listen);
        if (spk_ok(h)) {
            sound(h, 1000, 8000);       /* handshake */
            say("@@speed 48000 / 31200 bit/s (V.90)");
            say("@@state connected");
            sound(h, 2000, 16000);      /* data mode */
            say("21:00:05 WARNING Retrain: the Dreamcast asked to train again. The connection pauses for about 15 s");
            say("@@retrain 1");
            sound(h, 3000, 8000);       /* the retrain's training */
            say("@@speed 46667 / 31200 bit/s (V.90)");
            sound(h, 4000, 16000);      /* data mode again */
            spk_close(h);
        }
    } else {
        say("@@speed 46667");
    }
    if (strcmp(mode, "retrain"))
        say("@@state connected");
    say(!strcmp(mode, "quake") ? "@@dns master.q3.example.net" : "@@dns ship.sylverant.net");
    say("last line without a newline at the end");
    printf("partial");          /* half a line: the GUI must wait for the rest */
    fflush(stdout);
    while (fgets(line, sizeof line, stdin)) {
        if (!strncmp(line, "stop", 4))
            break;
        if (!strncmp(line, "dead-sites ", 11) || !strncmp(line, "vmu-2d ", 7) || !strncmp(line, "vmu-blue ", 9)) {   /* the live VMU Cloud switch */
            line[strcspn(line, "\r\n")] = 0;
            note(line);
        }
    }
    note("got stop");
    say("");
    say("@@state stopped");
    return 0;
}
