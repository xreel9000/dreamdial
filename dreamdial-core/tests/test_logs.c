/* SPDX-License-Identifier: MPL-2.0 */
/* test_logs.c - session log names and the clean-up of old log days (util/logs.c),
 * in a scratch folder. Built with LOGS_MAX_REC_BYTES 3000 so the size cap shows. */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "../src/platform/plat.h"
#include "../src/util/logs.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); } } while (0)

static char root[300];

static void path(char *out, size_t cap, const char *rel)
{
    snprintf(out, cap, "%s%c%s", root, PLAT_DIRSEP, rel);
}

static void day_name(char *out, size_t cap, time_t now, int days_ago)
{
    time_t t = now - (time_t)days_ago * 86400;
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    strftime(out, cap, "%Y-%m-%d", &tmv);
}

static void put(const char *rel, size_t n)
{
    char p[600];
    FILE *f;
    path(p, sizeof p, rel);
    if ((f = fopen(p, "wb")) != NULL) {
        while (n--)
            fputc('x', f);
        fclose(f);
    }
}

static int there(const char *rel)
{
    char p[600];
    FILE *f;
    path(p, sizeof p, rel);
    if (!(f = fopen(p, "rb")))
        return 0;
    fclose(f);
    return 1;
}

static void dir(const char *rel)
{
    char p[600];
    path(p, sizeof p, rel);
    plat_mkdir(p);
}

int main(void)
{
    time_t now = time(NULL);
    char d100[16], d45[16], d5[16], d0[16], rel[200], a[600], b[600];
    logs_pruned r;
    const char *tmp = getenv("TMPDIR");
#ifdef _WIN32
    if (!tmp)
        tmp = getenv("TEMP");
#endif
    snprintf(root, sizeof root, "%s%cdd-test-logs-%ld", tmp ? tmp : "/tmp", PLAT_DIRSEP, (long)now);
    plat_mkdir(root);
    day_name(d100, sizeof d100, now, 100);
    day_name(d45, sizeof d45, now, 45);
    day_name(d5, sizeof d5, now, 5);
    day_name(d0, sizeof d0, now, 0);

    /* 100 days old: the whole day goes, calls and all */
    dir(d100);
    snprintf(rel, sizeof rel, "%s%csession-10-00-00.log", d100, PLAT_DIRSEP); put(rel, 10);
    snprintf(rel, sizeof rel, "%s%ccall-10-05-00", d100, PLAT_DIRSEP); dir(rel);
    snprintf(rel, sizeof rel, "%s%ccall-10-05-00%ccall.log", d100, PLAT_DIRSEP, PLAT_DIRSEP); put(rel, 10);
    snprintf(rel, sizeof rel, "%s%ccall-10-05-00%ccall-rx.wav", d100, PLAT_DIRSEP, PLAT_DIRSEP); put(rel, 100);
    /* 45 days: past the recordings' 30 days, so the WAV goes, call.log and the session log stay */
    dir(d45);
    snprintf(rel, sizeof rel, "%s%csession-11-00-00.log", d45, PLAT_DIRSEP); put(rel, 10);
    snprintf(rel, sizeof rel, "%s%ccall-11-05-00", d45, PLAT_DIRSEP); dir(rel);
    snprintf(rel, sizeof rel, "%s%ccall-11-05-00%ccall.log", d45, PLAT_DIRSEP, PLAT_DIRSEP); put(rel, 10);
    snprintf(rel, sizeof rel, "%s%ccall-11-05-00%ccall-rx.wav", d45, PLAT_DIRSEP, PLAT_DIRSEP); put(rel, 200);
    /* 5 days and today: young, but 2000 + 2000 bytes is over the 3000 cap, so the older one goes */
    dir(d5);
    snprintf(rel, sizeof rel, "%s%ccall-12-00-00", d5, PLAT_DIRSEP); dir(rel);
    snprintf(rel, sizeof rel, "%s%ccall-12-00-00%ccall-both.wav", d5, PLAT_DIRSEP, PLAT_DIRSEP); put(rel, 2000);
    dir(d0);
    snprintf(rel, sizeof rel, "%s%ccall-13-00-00", d0, PLAT_DIRSEP); dir(rel);
    snprintf(rel, sizeof rel, "%s%ccall-13-00-00%ccall-both.wav", d0, PLAT_DIRSEP, PLAT_DIRSEP); put(rel, 2000);
    /* not a day folder: never touched, however old its files */
    dir("notes");
    put("notes" "/" "old.wav", 5000);
    put("readme.txt", 10);

    r = logs_prune(root, now);
    CHECK(r.days == 1);
    CHECK(r.recordings == 2);
    CHECK(r.bytes == 200 + 2000);
    path(a, sizeof a, d100);
    CHECK(plat_file_mtime(a) < 0);                               /* the old day is gone */
    snprintf(rel, sizeof rel, "%s%csession-11-00-00.log", d45, PLAT_DIRSEP); CHECK(there(rel));
    snprintf(rel, sizeof rel, "%s%ccall-11-05-00%ccall.log", d45, PLAT_DIRSEP, PLAT_DIRSEP); CHECK(there(rel));
    snprintf(rel, sizeof rel, "%s%ccall-11-05-00%ccall-rx.wav", d45, PLAT_DIRSEP, PLAT_DIRSEP); CHECK(!there(rel));
    snprintf(rel, sizeof rel, "%s%ccall-12-00-00%ccall-both.wav", d5, PLAT_DIRSEP, PLAT_DIRSEP); CHECK(!there(rel));
    snprintf(rel, sizeof rel, "%s%ccall-13-00-00%ccall-both.wav", d0, PLAT_DIRSEP, PLAT_DIRSEP); CHECK(there(rel));
    CHECK(there("notes" "/" "old.wav"));
    CHECK(there("readme.txt"));
    r = logs_prune(root, now);                                   /* nothing more to do */
    CHECK(r.days == 0 && r.recordings == 0);

    /* session logs: today's folder, a new name when the second is taken */
    CHECK(logs_session_path(root, now, a, sizeof a) == 0);
    CHECK(strstr(a, d0) != NULL && strstr(a, "session-") != NULL && strstr(a, ".log") != NULL);
    {
        FILE *f = fopen(a, "w");
        CHECK(f != NULL);
        if (f)
            fclose(f);
    }
    CHECK(logs_session_path(root, now, b, sizeof b) == 0);
    CHECK(strcmp(a, b) != 0 && strstr(b, "-2.log") != NULL);
    remove(a);

#ifndef _WIN32
    /* links are never followed: an old day folder that's a link is removed
     * itself, a call folder link is skipped, and what they point to stays */
    {
        char out[320], wav[400], lnk[600];
        snprintf(out, sizeof out, "%s-outside", root);
        plat_mkdir(out);
        snprintf(wav, sizeof wav, "%s/call-both.wav", out);
        {
            FILE *f = fopen(wav, "wb");
            int n = 5000;                   /* over the cap: would go if followed */
            if (f) {
                while (n--)
                    fputc('x', f);
                fclose(f);
            }
        }
        path(lnk, sizeof lnk, d100);
        CHECK(symlink(out, lnk) == 0);
        snprintf(rel, sizeof rel, "%s%ccall-09-00-00", d0, PLAT_DIRSEP);
        path(b, sizeof b, rel);
        CHECK(symlink(out, b) == 0);
        r = logs_prune(root, now);
        CHECK(r.days == 1 && r.recordings == 0);
        CHECK(!plat_is_link(lnk));                              /* the old day link is gone */
        CHECK(plat_file_mtime(wav) >= 0);                       /* what it pointed to isn't */
        remove(b);
        remove(wav);

        /* a logs folder that is itself a link: nothing in it is pruned */
        {
            char old[700], lnkdir[400];
            snprintf(old, sizeof old, "%s/%s", out, d100);
            plat_mkdir(old);
            snprintf(lnkdir, sizeof lnkdir, "%s-link", root);
            CHECK(symlink(out, lnkdir) == 0);
            r = logs_prune(lnkdir, now);
            CHECK(r.days == 0 && r.recordings == 0);
            CHECK(plat_mkdir(old) == 0 && plat_rmdir(old) == 0);  /* still there */
            remove(lnkdir);
        }
        plat_rmdir(out);
    }

    /* a fresh install: the logs folder's parents don't exist yet */
    {
        char fresh[400], deep[500];
        snprintf(fresh, sizeof fresh, "%s-fresh", root);
        snprintf(deep, sizeof deep, "%s/state/dreamdial/logs", fresh);
        CHECK(logs_session_path(deep, now, b, sizeof b) == 0);
        CHECK(plat_file_mtime(deep) >= 0);
        snprintf(a, sizeof a, "%s/%s", deep, d0);
        plat_rmdir(a);
        plat_rmdir(deep);
        snprintf(a, sizeof a, "%s/state/dreamdial", fresh); plat_rmdir(a);
        snprintf(a, sizeof a, "%s/state", fresh); plat_rmdir(a);
        plat_rmdir(fresh);
    }
#endif

    /* clean up the scratch folder */
    snprintf(rel, sizeof rel, "%s%ccall-11-05-00%ccall.log", d45, PLAT_DIRSEP, PLAT_DIRSEP); path(a, sizeof a, rel); remove(a);
    snprintf(rel, sizeof rel, "%s%csession-11-00-00.log", d45, PLAT_DIRSEP); path(a, sizeof a, rel); remove(a);
    snprintf(rel, sizeof rel, "%s%ccall-13-00-00%ccall-both.wav", d0, PLAT_DIRSEP, PLAT_DIRSEP); path(a, sizeof a, rel); remove(a);
    path(a, sizeof a, "notes/old.wav"); remove(a);
    path(a, sizeof a, "readme.txt"); remove(a);
    {
        const char *dirs[] = { "call-11-05-00", "call-12-00-00", "call-13-00-00" };
        const char *days[] = { d45, d5, d0 };
        int k;
        for (k = 0; k < 3; k++) {
            snprintf(rel, sizeof rel, "%s%c%s", days[k], PLAT_DIRSEP, dirs[k]); path(a, sizeof a, rel); plat_rmdir(a);
            path(a, sizeof a, days[k]); plat_rmdir(a);
        }
    }
    path(a, sizeof a, "notes"); plat_rmdir(a);
    plat_rmdir(root);

    printf("test_logs: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
