/* fake_engine.c - a stand-in for dreamdial-core in tests/test_gui.py (Linux,
 * and Windows under Wine): prints "@@" status lines like the real engine and
 * stops on a "stop" line or the end of stdin.
 *
 * What it does comes from the file named in FAKE_ENGINE_MODE_FILE (one word):
 *   call   start, listen, take a call (speed, DNS lookup), wait for stop
 *   quake  the same, but the lookup is a game server nobody knows yet
 *   crash  start, listen, then exit with code 3
 *   error  report an error, then "stopped", exit 0 (like "No modem found")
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
static void nap(void) { Sleep(200); }
#else
#include <time.h>
static void nap(void)
{
    struct timespec ts = {0, 200000000L};
    nanosleep(&ts, NULL);
}
#endif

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
    f = fopen(getenv("FAKE_ENGINE_MODE_FILE"), "r");
    if (f) {
        if (!fgets(mode, sizeof mode, f))
            mode[0] = 0;
        fclose(f);
    }
    mode[strcspn(mode, "\r\n ")] = 0;

    say("@@state starting");
    if (!strcmp(mode, "error")) {
        say("@@error No modem found");
        say("@@state stopped");
        return 0;
    }
    say("@@modem Fake Modem 56k");
    say("@@state listening");
    say("21:00:00 INFO    waiting for a call");
    if (!strcmp(mode, "crash")) {
        nap();
        return 3;
    }
    nap();
    say("@@state answering");
    say("@@speed 46667");
    say("@@state connected");
    say(!strcmp(mode, "quake") ? "@@dns master.q3.example.net" : "@@dns ship.sylverant.net");
    say("last line without a newline at the end");
    printf("partial");          /* half a line: the GUI must wait for the rest */
    fflush(stdout);
    while (fgets(line, sizeof line, stdin))
        if (!strncmp(line, "stop", 4))
            break;
    note("got stop");
    say("");
    say("@@state stopped");
    return 0;
}
