/* SPDX-License-Identifier: MPL-2.0 */
/* net.c - see net.h */
#ifndef _WIN32
#  define _POSIX_C_SOURCE 200809L
#endif
#include "net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  include <winsock2.h>
#  include <windows.h>
typedef SOCKET sock_t;
#  define CLOSESOCK closesocket
#  define BADSOCK INVALID_SOCKET
static CRITICAL_SECTION qlock;
#  define LOCK() EnterCriticalSection(&qlock)
#  define UNLOCK() LeaveCriticalSection(&qlock)
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <pthread.h>
#  include <sys/socket.h>
#  include <unistd.h>
#  include <time.h>
typedef int sock_t;
#  define CLOSESOCK close
#  define BADSOCK (-1)
static pthread_mutex_t qlock = PTHREAD_MUTEX_INITIALIZER;
#  define LOCK() pthread_mutex_lock(&qlock)
#  define UNLOCK() pthread_mutex_unlock(&qlock)
#endif

static int g_port;
static char g_token[128];

void sleep_ms(int ms)
{
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

void net_init(int port, const char *token)
{
#ifdef _WIN32
    WSADATA w;
    WSAStartup(MAKEWORD(2, 2), &w);
    InitializeCriticalSection(&qlock);
#endif
    g_port = port;
    snprintf(g_token, sizeof g_token, "%s", token);
}

static sock_t connect_local(void)
{
    struct sockaddr_in a;
    sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == BADSOCK)
        return BADSOCK;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)g_port);
    a.sin_addr.s_addr = htonl(0x7f000001);   /* 127.0.0.1 */
    if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
        CLOSESOCK(s);
        return BADSOCK;
    }
    return s;
}

static int send_all(sock_t s, const char *p, size_t n)
{
    while (n) {
        int k = send(s, p, (int)n, 0);
        if (k <= 0)
            return -1;
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

static int send_request(sock_t s, const char *method, const char *path, const char *body)
{
    char head[1024];
    size_t blen = body ? strlen(body) : 0;
    int n = snprintf(head, sizeof head,
                     "%s %s HTTP/1.0\r\nHost: 127.0.0.1\r\nX-Token: %s\r\n"
                     "Content-Type: application/json\r\nContent-Length: %lu\r\n\r\n",
                     method, path, g_token, (unsigned long)blen);
    if (n <= 0 || (size_t)n >= sizeof head)
        return -1;
    if (send_all(s, head, (size_t)n) || (blen && send_all(s, body, blen)))
        return -1;
    return 0;
}

/* the whole reply, headers too; NULL if the server couldn't be reached */
static char *exchange(const char *method, const char *path, const char *json_body, size_t *out_len)
{
    sock_t s = connect_local();
    size_t cap = 65536, len = 0;
    char *buf;
    if (s == BADSOCK)
        return NULL;
    if (send_request(s, method, path, json_body) || !(buf = malloc(cap))) {
        CLOSESOCK(s);
        return NULL;
    }
    for (;;) {                                  /* HTTP/1.0: read until the server closes */
        int k;
        if (cap - len < 4096) {
            char *nb = realloc(buf, cap * 2);
            if (!nb) {
                free(buf);
                CLOSESOCK(s);
                return NULL;
            }
            buf = nb;
            cap *= 2;
        }
        k = recv(s, buf + len, (int)(cap - len - 1), 0);
        if (k <= 0)
            break;
        len += (size_t)k;
    }
    CLOSESOCK(s);
    buf[len] = 0;
    *out_len = len;
    return buf;
}

char *http_request(const char *method, const char *path, const char *json_body)
{
    size_t len = 0;
    char *buf = exchange(method, path, json_body, &len), *body = buf ? strstr(buf, "\r\n\r\n") : NULL;
    if (!body) {
        free(buf);
        return NULL;
    }
    memmove(buf, body + 4, len - (size_t)(body + 4 - buf) + 1);
    return buf;
}

char *http_get(const char *path, size_t *len, int *status, char *name, size_t name_cap)
{
    size_t total = 0;
    char *buf = exchange("GET", path, NULL, &total), *body = buf ? strstr(buf, "\r\n\r\n") : NULL, *p, *e;
    *status = 0;
    *len = 0;
    if (!body) {
        free(buf);
        return NULL;
    }
    *body = 0;
    if ((p = strchr(buf, ' ')) != NULL)
        *status = atoi(p + 1);
    if (name && name_cap) {
        name[0] = 0;
        if ((p = strstr(buf, "filename=\"")) != NULL && (e = strchr(p + 10, '"')) != NULL)
            snprintf(name, name_cap, "%.*s", (int)(e - p - 10), p + 10);
    }
    *len = total - (size_t)(body + 4 - buf);
    if ((p = strstr(buf, "Content-Length: ")) == NULL || strtoul(p + 16, NULL, 10) != *len) {
        *status = 0;                            /* it broke off part way */
        *len = 0;
        free(buf);
        return NULL;
    }
    memmove(buf, body + 4, *len + 1);
    return buf;
}

void net_lock(void) { LOCK(); }
void net_unlock(void) { UNLOCK(); }

/* ----- message queue ----- */
typedef struct qnode { char *msg; struct qnode *next; } qnode;
static qnode *qhead, *qtail;

void queue_push(char *msg)
{
    qnode *n = msg ? malloc(sizeof *n) : NULL;
    if (!n) {
        free(msg);
        return;
    }
    n->msg = msg;
    n->next = NULL;
    LOCK();
    if (qtail)
        qtail->next = n;
    else
        qhead = n;
    qtail = n;
    UNLOCK();
}

char *queue_pop(void)
{
    qnode *n;
    char *m = NULL;
    LOCK();
    n = qhead;
    if (n) {
        qhead = n->next;
        if (!qhead)
            qtail = NULL;
    }
    UNLOCK();
    if (n) {
        m = n->msg;
        free(n);
    }
    return m;
}

static char *dupstr(const char *s)
{
    char *d = malloc(strlen(s) + 1);
    if (d)
        strcpy(d, s);
    return d;
}

/* ----- threads ----- */
typedef struct { void (*fn)(void *); void *arg; } thr_start;

#ifdef _WIN32
static DWORD WINAPI thr_main(LPVOID p)
#else
static void *thr_main(void *p)
#endif
{
    thr_start t = *(thr_start *)p;
    free(p);
    t.fn(t.arg);
    return 0;
}

void run_thread(void (*fn)(void *), void *arg)
{
    thr_start *t = malloc(sizeof *t);
    if (!t)
        return;
    t->fn = fn;
    t->arg = arg;
#ifdef _WIN32
    {
        HANDLE h = CreateThread(NULL, 0, thr_main, t, 0, NULL);
        if (h)
            CloseHandle(h);
        else
            free(t);
    }
#else
    {
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &at, thr_main, t) != 0)
            free(t);
        pthread_attr_destroy(&at);
    }
#endif
}

/* ----- server-sent events ----- */
static void events_loop(void *unused)
{
    int fails = 0;
    (void)unused;
    for (;;) {
        sock_t s = connect_local();
        if (s != BADSOCK && send_request(s, "GET", "/events", NULL) == 0) {
            size_t cap = 65536, len = 0;
            char *buf = malloc(cap);
            int past_headers = 0;
            fails = 0;
            for (; buf;) {
                char *end;
                int k;
                if (cap - len < 8192) {
                    char *nb = realloc(buf, cap * 2);
                    if (!nb)
                        break;
                    buf = nb;
                    cap *= 2;
                }
                k = recv(s, buf + len, (int)(cap - len - 1), 0);
                if (k <= 0)
                    break;
                len += (size_t)k;
                buf[len] = 0;
                if (!past_headers) {
                    char *h = strstr(buf, "\r\n\r\n");
                    if (!h)
                        continue;
                    past_headers = 1;
                    len -= (size_t)(h + 4 - buf);
                    memmove(buf, h + 4, len + 1);
                }
                /* events are separated by a blank line; ours are single "data: {...}" lines */
                while ((end = strstr(buf, "\n\n")) != NULL) {
                    *end = 0;
                    if (strncmp(buf, "data: ", 6) == 0)
                        queue_push(dupstr(buf + 6));
                    len -= (size_t)(end + 2 - buf);
                    memmove(buf, end + 2, len + 1);
                }
            }
            free(buf);
        }
        if (s != BADSOCK)
            CLOSESOCK(s);
        if (++fails == 6)                       /* ~3 s without the server */
            queue_push(dupstr("{\"type\":\"_gone\"}"));
        sleep_ms(500);
    }
}

void events_start(void)
{
    run_thread(events_loop, NULL);
}
