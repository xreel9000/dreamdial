/* SPDX-License-Identifier: MPL-2.0 */
/* speaker.c - the handshake speaker of dreamdial-gui; see speaker.h. */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#define _GNU_SOURCE                 /* F_SETPIPE_SZ */
#endif
#include "speaker.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../platform/plat.h"

#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#define FS 8000
#define AFTER_DATA (FS / 2)         /* heard until 0.5 s into data mode */
#define FADE_STEP (1.0 / 240.0)     /* 30 ms fades at 8 kHz */
#define CHUNK 2048                  /* bytes read at a time (128 ms) */

struct speaker {
    char where[300];
    char file[1024];                /* DREAMDIAL_SPEAKER_FILE ("" = play it) */
    plat_thread *thread;
    plat_mutex *mu;
    /* under mu */
    int enabled, always, stopping;
    unsigned call_gen;
    int data_pending, retrain_pending;
#ifdef _WIN32
    HANDLE pipe;
#else
    const char *const *player;      /* argv of the player program */
#endif
};

/* ---- where the sound goes: a player (or the test file) ---- */

typedef struct {
    speaker *s;
    FILE *f;                        /* test file */
#ifdef _WIN32
    HWAVEOUT wo;
#define NBUF 6
#define BUFN 320                    /* samples: 40 ms */
    WAVEHDR hdr[NBUF];
    int16_t buf[NBUF][BUFN];
    int prepared[NBUF];
    int16_t cur[BUFN];
    int cur_n;
#else
    pid_t pid;
    int fd;
#endif
    int open;
} sink;

#ifndef _WIN32
extern char **environ;          /* the player needs XDG_RUNTIME_DIR etc. to find the sound server */
#endif

static int sink_open(sink *k)
{
    if (k->open)
        return 1;
    if (k->s->file[0]) {
        k->f = fopen(k->s->file, "ab");
        k->open = k->f != NULL;
        return k->open;
    }
#ifdef _WIN32
    {
        WAVEFORMATEX wf;
        memset(&wf, 0, sizeof wf);
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = 1;
        wf.nSamplesPerSec = FS;
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = 2;
        wf.nAvgBytesPerSec = FS * 2;
        if (waveOutOpen(&k->wo, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR)
            return 0;
        memset(k->prepared, 0, sizeof k->prepared);
        k->cur_n = 0;
    }
#else
    {
        int p[2];
        posix_spawn_file_actions_t fa;
        posix_spawnattr_t at;
        sigset_t def;
        if (pipe(p) < 0)
            return 0;
        fcntl(p[1], F_SETFD, FD_CLOEXEC);
#ifdef F_SETPIPE_SZ
        fcntl(p[1], F_SETPIPE_SZ, 4096);    /* 256 ms at most between us and the player */
#endif
        fcntl(p[1], F_SETFL, O_NONBLOCK);
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, p[0], 0);
        posix_spawn_file_actions_addclose(&fa, p[0]);
        posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_adddup2(&fa, 1, 2);
        posix_spawnattr_init(&at);
        sigemptyset(&def);
        sigaddset(&def, SIGPIPE);            /* we ignore it; the player shouldn't */
        posix_spawnattr_setsigdefault(&at, &def);
        posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGDEF);
        if (posix_spawnp(&k->pid, k->s->player[0], &fa, &at, (char *const *)k->s->player, environ) != 0) {
            close(p[1]);
            k->pid = 0;
        }
        posix_spawn_file_actions_destroy(&fa);
        posix_spawnattr_destroy(&at);
        close(p[0]);
        if (!k->pid)
            return 0;
        k->fd = p[1];
    }
#endif
    k->open = 1;
    return 1;
}

/* Never waits: what doesn't fit is dropped (live, not late). */
static void sink_write(sink *k, const int16_t *v, int n)
{
    if (!k->open)
        return;
    if (k->f) {
        fwrite(v, 2, (size_t)n, k->f);
        fflush(k->f);
        return;
    }
#ifdef _WIN32
    while (n > 0) {
        int take = BUFN - k->cur_n, i, queued = 0, free_i = -1;
        if (take > n)
            take = n;
        memcpy(k->cur + k->cur_n, v, (size_t)take * 2);
        k->cur_n += take;
        v += take;
        n -= take;
        if (k->cur_n < BUFN)
            break;
        k->cur_n = 0;
        for (i = 0; i < NBUF; i++) {
            if (k->prepared[i] && (k->hdr[i].dwFlags & WHDR_DONE)) {
                waveOutUnprepareHeader(k->wo, &k->hdr[i], sizeof k->hdr[i]);
                k->prepared[i] = 0;
            }
            if (k->prepared[i])
                queued++;
            else if (free_i < 0)
                free_i = i;
        }
        if (free_i < 0 || queued >= 4)       /* 160 ms queued already: drop */
            continue;
        memcpy(k->buf[free_i], k->cur, sizeof k->cur);
        memset(&k->hdr[free_i], 0, sizeof k->hdr[free_i]);
        k->hdr[free_i].lpData = (LPSTR)k->buf[free_i];
        k->hdr[free_i].dwBufferLength = sizeof k->buf[free_i];
        if (waveOutPrepareHeader(k->wo, &k->hdr[free_i], sizeof k->hdr[free_i]) == MMSYSERR_NOERROR) {
            k->prepared[free_i] = 1;
            waveOutWrite(k->wo, &k->hdr[free_i], sizeof k->hdr[free_i]);
        }
    }
#else
    while (n > 0) {
        int take = n > 2048 ? 2048 : n;      /* <= PIPE_BUF bytes: all or nothing */
        if (write(k->fd, v, (size_t)take * 2) < 0 && errno != EAGAIN) {
            close(k->fd);                    /* the player died */
            waitpid(k->pid, NULL, 0);
            k->open = 0;
            return;
        }
        v += take;
        n -= take;
    }
#endif
}

/* Lets the player finish what it has (a fade-out), then closes it. */
static void sink_close(sink *k)
{
    if (!k->open)
        return;
    k->open = 0;
    if (k->f) {
        fclose(k->f);
        k->f = NULL;
        return;
    }
#ifdef _WIN32
    {
        int i, waited, busy;
        for (waited = 0; waited < 600; waited += 10) {
            for (i = busy = 0; i < NBUF; i++)
                if (k->prepared[i] && !(k->hdr[i].dwFlags & WHDR_DONE))
                    busy = 1;
            if (!busy)
                break;
            Sleep(10);
        }
        waveOutReset(k->wo);
        for (i = 0; i < NBUF; i++)
            if (k->prepared[i])
                waveOutUnprepareHeader(k->wo, &k->hdr[i], sizeof k->hdr[i]);
        waveOutClose(k->wo);
    }
#else
    close(k->fd);
    waitpid(k->pid, NULL, 0);
#endif
}

/* ---- one stream = one call: what is heard of it ---- */

typedef struct {
    sink k;
    long n;                         /* samples of this call so far */
    long cut_at;                    /* data mode + 0.5 s; -1 = not yet */
    unsigned gen;
    double gain;
    uint8_t odd;                    /* half a sample left from the last read */
    int have_odd;
} stream;

static void stream_begin(stream *st, speaker *s)
{
    memset(st, 0, sizeof *st);
    st->k.s = s;
    st->cut_at = -1;
    plat_mutex_lock(s->mu);
    st->gen = s->call_gen;
    s->data_pending = 0;
    plat_mutex_unlock(s->mu);
}

static void stream_feed(stream *st, speaker *s, const uint8_t *b, size_t len)
{
    int16_t v[CHUNK / 2 + 1];
    int n = 0, i, enabled, always, audible;
    size_t j = 0;
    if (st->have_odd && len) {
        v[n++] = (int16_t)(st->odd | b[0] << 8);
        st->have_odd = 0;
        j = 1;
    }
    for (; j + 1 < len; j += 2)
        v[n++] = (int16_t)(b[j] | b[j + 1] << 8);
    if (j < len) {
        st->odd = b[j];
        st->have_odd = 1;
    }
    plat_mutex_lock(s->mu);
    if (st->gen != s->call_gen) {           /* a new call on the same stream */
        st->gen = s->call_gen;
        st->n = 0;
        st->cut_at = -1;
    }
    if (s->retrain_pending) {
        s->retrain_pending = 0;
        st->cut_at = -1;                    /* fades back in */
    }
    if (s->data_pending) {
        s->data_pending = 0;
        if (st->cut_at < 0)
            st->cut_at = st->n + AFTER_DATA;
    }
    enabled = s->enabled;
    always = s->always;
    plat_mutex_unlock(s->mu);
    audible = enabled && (always || st->cut_at < 0 || st->n < st->cut_at);
    st->n += n;
    if (!audible && st->gain <= 0.0) {
        sink_close(&st->k);                 /* muted: no player stream left open */
        return;
    }
    for (i = 0; i < n; i++) {
        st->gain += audible ? FADE_STEP : -FADE_STEP;
        if (st->gain > 1.0)
            st->gain = 1.0;
        else if (st->gain < 0.0)
            st->gain = 0.0;
        v[i] = (int16_t)(v[i] * st->gain);
    }
    if (sink_open(&st->k))
        sink_write(&st->k, v, n);
}

static int stopping(speaker *s)
{
    int r;
    plat_mutex_lock(s->mu);
    r = s->stopping;
    plat_mutex_unlock(s->mu);
    return r;
}

/* ---- the thread: wait for a call's stream, play it, again ---- */

#ifdef _WIN32
/* 1 = done (*got bytes), 0 = the engine went away, -1 = we're stopping */
static int ov_wait(speaker *s, OVERLAPPED *ov, DWORD *got)
{
    for (;;) {
        DWORD w = WaitForSingleObject(ov->hEvent, 250);
        if (w == WAIT_OBJECT_0)
            return GetOverlappedResult(s->pipe, ov, got, FALSE) ? 1 : 0;
        if (stopping(s)) {
            CancelIo(s->pipe);
            GetOverlappedResult(s->pipe, ov, got, TRUE);
            return -1;
        }
    }
}

static void run(void *ctx)
{
    speaker *s = ctx;
    OVERLAPPED ov;
    uint8_t buf[CHUNK];
    stream st;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    while (!stopping(s)) {
        DWORD got = 0;
        int r = 1;
        ResetEvent(ov.hEvent);
        if (!ConnectNamedPipe(s->pipe, &ov)) {
            DWORD e = GetLastError();
            if (e == ERROR_IO_PENDING)
                r = ov_wait(s, &ov, &got);
            else if (e != ERROR_PIPE_CONNECTED)
                r = 0;
        }
        if (r < 0)
            break;
        if (r == 0) {
            DisconnectNamedPipe(s->pipe);
            Sleep(250);
            continue;
        }
        stream_begin(&st, s);
        for (;;) {
            ResetEvent(ov.hEvent);
            if (ReadFile(s->pipe, buf, sizeof buf, &got, &ov))
                r = 1;
            else if (GetLastError() == ERROR_IO_PENDING)
                r = ov_wait(s, &ov, &got);
            else
                r = 0;
            if (r <= 0 || got == 0)
                break;
            stream_feed(&st, s, buf, got);
        }
        sink_close(&st.k);
        DisconnectNamedPipe(s->pipe);
        if (r < 0)
            break;
    }
    CloseHandle(ov.hEvent);
}
#else
static void run(void *ctx)
{
    speaker *s = ctx;
    uint8_t buf[CHUNK];
    stream st;
    while (!stopping(s)) {
        int fd = open(s->where, O_RDONLY | O_NONBLOCK | O_CLOEXEC), started = 0;
        if (fd < 0) {
            plat_sleep_ms(1000);
            continue;
        }
#ifdef F_SETPIPE_SZ
        fcntl(fd, F_SETPIPE_SZ, 4096);       /* the engine's side: 256 ms at most */
#endif
        while (!stopping(s)) {
            struct pollfd p = {fd, POLLIN, 0};
            ssize_t got;
            if (poll(&p, 1, 250) <= 0)
                continue;
            got = read(fd, buf, sizeof buf);
            if (got < 0 && (errno == EAGAIN || errno == EINTR))
                continue;
            if (got <= 0) {
                if (!started)                /* POLLHUP before any writer: wait */
                    plat_sleep_ms(100);
                break;                       /* the engine closed it: this call's sound is over */
            }
            if (!started) {
                stream_begin(&st, s);
                started = 1;
            }
            stream_feed(&st, s, buf, (size_t)got);
        }
        if (started)
            sink_close(&st.k);
        close(fd);
    }
}

static const char *const PAPLAY[] = {"paplay", "--raw", "--format=s16le", "--rate=8000", "--channels=1",
                                     "--latency-msec=100", "--client-name=DreamDial",
                                     "--stream-name=Modem handshake", NULL};
static const char *const PWCAT[] = {"pw-cat", "--playback", "--format", "s16", "--rate", "8000",
                                    "--channels", "1", "--latency", "100ms", "-", NULL};
static const char *const APLAY[] = {"aplay", "-q", "-t", "raw", "-f", "S16_LE", "-r", "8000", "-c", "1", NULL};
#endif

speaker *speaker_start(void)
{
    speaker *s = calloc(1, sizeof *s);
    const char *f = getenv("DREAMDIAL_SPEAKER_FILE");
    if (!s)
        return NULL;
    if (f)
        snprintf(s->file, sizeof s->file, "%s", f);
#ifdef _WIN32
    snprintf(s->where, sizeof s->where, "\\\\.\\pipe\\dreamdial-handshake-%lu", (unsigned long)GetCurrentProcessId());
    s->pipe = CreateNamedPipeA(s->where, PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                               PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                               1, 4096, 4096, 0, NULL);
    if (s->pipe == INVALID_HANDLE_VALUE) {
        free(s);
        return NULL;
    }
#else
    {
        const char *dir = getenv("XDG_RUNTIME_DIR");
        struct stat st;
        if (s->file[0])
            s->player = NULL;
        else if (plat_have_program("paplay"))
            s->player = PAPLAY;
        else if (plat_have_program("pw-cat"))
            s->player = PWCAT;
        else if (plat_have_program("aplay"))
            s->player = APLAY;
        else {
            free(s);
            return NULL;
        }
        /* the process number too: a second DreamDial must not take this one's pipe away when it closes */
        snprintf(s->where, sizeof s->where, "%s/dreamdial-gui-%ld-%ld-handshake.fifo",
                 dir && dir[0] ? dir : "/tmp", (long)getuid(), (long)getpid());
        if (lstat(s->where, &st) == 0) {
            if (!S_ISFIFO(st.st_mode) || st.st_uid != getuid()) {   /* not ours: don't use it */
                free(s);
                return NULL;
            }
        } else if (mkfifo(s->where, 0600) < 0) {
            free(s);
            return NULL;
        }
    }
#endif
    s->mu = plat_mutex_new();
    s->enabled = 1;
    s->thread = plat_thread_start(run, s);
    if (!s->mu || !s->thread) {
        if (s->mu)
            plat_mutex_free(s->mu);
        free(s);
        return NULL;
    }
    return s;
}

void speaker_stop(speaker *s)
{
    if (!s)
        return;
    plat_mutex_lock(s->mu);
    s->stopping = 1;
    plat_mutex_unlock(s->mu);
    plat_thread_join(s->thread);
#ifdef _WIN32
    CloseHandle(s->pipe);
#else
    unlink(s->where);
#endif
    plat_mutex_free(s->mu);
    free(s);
}

const char *speaker_where(const speaker *s)
{
    return s->where;
}

void speaker_set(speaker *s, int enabled, int always)
{
    if (!s)
        return;
    plat_mutex_lock(s->mu);
    s->enabled = enabled;
    s->always = always;
    plat_mutex_unlock(s->mu);
}

void speaker_new_call(speaker *s)
{
    if (!s)
        return;
    plat_mutex_lock(s->mu);
    s->call_gen++;
    s->data_pending = s->retrain_pending = 0;
    plat_mutex_unlock(s->mu);
}

void speaker_retrain(speaker *s)
{
    if (!s)
        return;
    plat_mutex_lock(s->mu);
    s->retrain_pending = 1;
    s->data_pending = 0;
    plat_mutex_unlock(s->mu);
}

void speaker_data_mode(speaker *s)
{
    if (!s)
        return;
    plat_mutex_lock(s->mu);
    s->data_pending = 1;
    plat_mutex_unlock(s->mu);
}
