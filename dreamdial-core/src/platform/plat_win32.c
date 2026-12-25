/* SPDX-License-Identifier: MPL-2.0 */
/* plat_win32.c - plat.h for Windows. Built against the XP API
 * (_WIN32_WINNT 0x0501), so the same code runs on XP and later.
 *
 *  - sockets: Winsock 2, waited on with select() (XP has no WSAPoll)
 *  - serial:  COM port with non-blocking style timeouts, polled every 1 ms
 *             while waiting (timeBeginPeriod(1))
 *  - ping:    Windows has no ping socket; plat_icmp_open() returns a
 *             loopback UDP socket, each echo runs IcmpSendEcho() in a short
 *             worker thread and the reply comes back through that socket, so
 *             nat.c sees the same thing as on Linux.
 */
#define FD_SETSIZE 1100
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0501
#endif
#define WIN32_LEAN_AND_MEAN

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <rpc.h>
#include <mmsystem.h>
#include <wincrypt.h>
#include <setupapi.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "plat.h"

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

/* ------------------------------------------------------------ basics */

int plat_init(void)
{
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0)
        return -1;
    timeBeginPeriod(1);
    return 0;
}

uint64_t plat_now_ms(void)
{
    /* timeGetTime wraps every 49.7 days: count its half turns (odd = its top bit is set).
     * Several threads ask at once, so: no lock (the sound thread must never wait), and the
     * count is read before the time. A time read first could look older than another
     * thread's, like a wrap, and the clock would jump 49.7 days ahead. */
    static volatile LONG halves;
    LONG n = InterlockedCompareExchange(&halves, 0, 0);
    DWORD now = timeGetTime();
    if ((DWORD)(n & 1) != now >> 31) {
        InterlockedCompareExchange(&halves, n + 1, n);
        n++;
    }
    return ((uint64_t)(uint32_t)n << 31) | (now & 0x7FFFFFFFu);
}

typedef BOOLEAN(WINAPI *rtlgenrandom_fn)(PVOID, ULONG);

uint32_t plat_random32(void)
{
    static rtlgenrandom_fn gen;
    static int tried;
    uint32_t v = 0;
    if (!tried) {
        HMODULE h = LoadLibraryA("advapi32.dll");
        tried = 1;
        if (h)
            gen = (rtlgenrandom_fn)(void (*)(void))GetProcAddress(h, "SystemFunction036");
    }
    if (gen && gen(&v, sizeof v))
        return v;
    return (uint32_t)plat_now_ms() * 2654435761u ^ (uint32_t)GetCurrentProcessId();
}

struct plat_thread {
    HANDLE th;
    void (*fn)(void *ctx);
    void *ctx;
};

static DWORD WINAPI thread_main(LPVOID a)
{
    plat_thread *t = a;
    t->fn(t->ctx);
    return 0;
}

plat_thread *plat_thread_start(void (*fn)(void *ctx), void *ctx)
{
    plat_thread *t = calloc(1, sizeof *t);
    if (!t)
        return NULL;
    t->fn = fn;
    t->ctx = ctx;
    t->th = CreateThread(NULL, 256 * 1024, thread_main, t, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!t->th) {
        free(t);
        return NULL;
    }
    return t;
}

void plat_thread_join(plat_thread *t)
{
    if (!t)
        return;
    WaitForSingleObject(t->th, INFINITE);
    CloseHandle(t->th);
    free(t);
}

int plat_thread_realtime(void)
{
    return SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL) != 0;
}

void plat_sleep_ms(unsigned ms)
{
    Sleep(ms);
}

/* ------------------------------------------------------------ sockets */

static void mkaddr(struct sockaddr_in *sa, uint32_t ip, uint16_t port)
{
    memset(sa, 0, sizeof *sa);
    sa->sin_family = AF_INET;
    sa->sin_addr.s_addr = htonl(ip);
    sa->sin_port = htons(port);
}

static int set_nonblock(SOCKET s)
{
    u_long one = 1;
    SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
    return ioctlsocket(s, FIONBIO, &one) == 0 ? 0 : -1;
}

static long ret(int r, int udp)
{
    int e;
    if (r >= 0)
        return r;
    e = WSAGetLastError();
    if (e == WSAEWOULDBLOCK || e == WSAEINTR || e == WSAEINPROGRESS)
        return PLAT_AGAIN;
    /* UDP: an ICMP "unreachable" for an earlier send, or a datagram larger
     * than the buffer (dropped): nothing to read now, not a dead socket */
    if (udp && (e == WSAECONNRESET || e == WSAEMSGSIZE || e == WSAENETRESET))
        return PLAT_AGAIN;
    return PLAT_ERR;
}

plat_sock plat_tcp_connect(uint32_t ip, uint16_t port)
{
    struct sockaddr_in sa;
    BOOL one = TRUE;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET)
        return PLAT_BADSOCK;
    if (set_nonblock(s) < 0) {
        closesocket(s);
        return PLAT_BADSOCK;
    }
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    mkaddr(&sa, ip, port);
    if (connect(s, (struct sockaddr *)&sa, sizeof sa) == SOCKET_ERROR &&
        WSAGetLastError() != WSAEWOULDBLOCK) {
        closesocket(s);
        return PLAT_BADSOCK;
    }
    return (plat_sock)s;
}

int plat_connect_error(plat_sock s)
{
    int err = 0, len = sizeof err;
    if (getsockopt((SOCKET)s, SOL_SOCKET, SO_ERROR, (char *)&err, &len) == SOCKET_ERROR)
        return WSAGetLastError() ? WSAGetLastError() : -1;
    return err;
}

plat_sock plat_tcp_listen(uint16_t port)
{
    struct sockaddr_in sa;
    BOOL excl = TRUE;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET)
        return PLAT_BADSOCK;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&excl, sizeof excl);
    mkaddr(&sa, 0, port);
    if (set_nonblock(s) < 0 || bind(s, (struct sockaddr *)&sa, sizeof sa) == SOCKET_ERROR ||
        listen(s, 8) == SOCKET_ERROR) {
        closesocket(s);
        return PLAT_BADSOCK;
    }
    return (plat_sock)s;
}

plat_sock plat_tcp_accept(plat_sock ls, uint32_t *ip, uint16_t *port)
{
    struct sockaddr_in sa;
    int len = sizeof sa;
    BOOL one = TRUE;
    SOCKET s = accept((SOCKET)ls, (struct sockaddr *)&sa, &len);
    if (s == INVALID_SOCKET)
        return PLAT_BADSOCK;
    if (set_nonblock(s) < 0) {
        closesocket(s);
        return PLAT_BADSOCK;
    }
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    if (ip)
        *ip = ntohl(sa.sin_addr.s_addr);
    if (port)
        *port = ntohs(sa.sin_port);
    return (plat_sock)s;
}

uint32_t plat_local_ip_towards(uint32_t ip)
{
    struct sockaddr_in sa;
    int len = sizeof sa;
    uint32_t me = 0;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET)
        return 0;
    mkaddr(&sa, ip, 9);
    if (connect(s, (struct sockaddr *)&sa, sizeof sa) == 0 && getsockname(s, (struct sockaddr *)&sa, &len) == 0)
        me = ntohl(sa.sin_addr.s_addr);
    closesocket(s);
    return me;
}

uint32_t plat_sock_local_ip(plat_sock s)
{
    struct sockaddr_in sa;
    int len = sizeof sa;
    if (getsockname((SOCKET)s, (struct sockaddr *)&sa, &len) == SOCKET_ERROR || sa.sin_family != AF_INET)
        return 0;
    return ntohl(sa.sin_addr.s_addr);
}

static SOCKET udp_socket(uint32_t ip, uint16_t port, uint16_t *bound)
{
    struct sockaddr_in sa;
    int len = sizeof sa;
    BOOL excl = TRUE, no = FALSE;
    DWORD dummy = 0;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET)
        return INVALID_SOCKET;
    if (set_nonblock(s) < 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    /* no other program may grab the same port while we hold it */
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&excl, sizeof excl);
    /* don't fail recvfrom because of an old ICMP port unreachable */
    WSAIoctl(s, SIO_UDP_CONNRESET, &no, sizeof no, NULL, 0, &dummy, NULL, NULL);
    mkaddr(&sa, ip, port);
    if (bind(s, (struct sockaddr *)&sa, sizeof sa) == SOCKET_ERROR) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    if (bound) {
        if (getsockname(s, (struct sockaddr *)&sa, &len) == 0)
            *bound = ntohs(sa.sin_port);
        else
            *bound = port;
    }
    return s;
}

plat_sock plat_udp_open(uint16_t port, uint16_t *bound)
{
    SOCKET s = udp_socket(0, port, bound);
    return s == INVALID_SOCKET ? PLAT_BADSOCK : (plat_sock)s;
}

/* ------------------------------------------------------------ ping */

#define PING_MAX_INFLIGHT 16
#define PING_TIMEOUT_MS 4000

static SOCKET g_icmp = INVALID_SOCKET;   /* the "ping socket" nat.c holds */
static uint16_t g_icmp_port;             /* its loopback port */
static volatile LONG g_inflight;

typedef struct {
    uint32_t dst;
    uint16_t port;      /* where to deliver the reply */
    uint16_t id, seq;
    size_t n;
    uint8_t data[1472];
} ping_job;

static DWORD WINAPI ping_thread(LPVOID arg)
{
    ping_job *j = arg;
    HANDLE h = IcmpCreateFile();
    if (h != INVALID_HANDLE_VALUE) {
        size_t cap = sizeof(ICMP_ECHO_REPLY) + j->n + 8 + 64;
        uint8_t *rep = malloc(cap);
        if (rep) {
            IPAddr dst = htonl(j->dst);
            DWORD got = IcmpSendEcho(h, dst, j->data, (WORD)j->n, NULL, rep, (DWORD)cap, PING_TIMEOUT_MS);
            ICMP_ECHO_REPLY *r = (ICMP_ECHO_REPLY *)rep;
            if (got > 0 && r->Status == IP_SUCCESS && r->DataSize <= sizeof j->data) {
                /* [source ip][icmp echo reply] to the loopback socket */
                uint8_t msg[4 + 8 + sizeof j->data];
                uint32_t from = ntohl(r->Address);
                SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                if (s != INVALID_SOCKET) {
                    struct sockaddr_in sa;
                    msg[0] = (uint8_t)(from >> 24);
                    msg[1] = (uint8_t)(from >> 16);
                    msg[2] = (uint8_t)(from >> 8);
                    msg[3] = (uint8_t)from;
                    msg[4] = 0;     /* echo reply */
                    msg[5] = 0;
                    msg[6] = msg[7] = 0;   /* checksum: nat.c fills it in */
                    msg[8] = (uint8_t)(j->id >> 8);
                    msg[9] = (uint8_t)j->id;
                    msg[10] = (uint8_t)(j->seq >> 8);
                    msg[11] = (uint8_t)j->seq;
                    memcpy(msg + 12, r->Data, r->DataSize);
                    mkaddr(&sa, INADDR_LOOPBACK, j->port);
                    sendto(s, (const char *)msg, (int)(12 + r->DataSize), 0, (struct sockaddr *)&sa, sizeof sa);
                    closesocket(s);
                }
            }
            free(rep);
        }
        IcmpCloseHandle(h);
    }
    free(j);
    InterlockedDecrement(&g_inflight);
    return 0;
}

plat_sock plat_icmp_open(void)
{
    SOCKET s;
    if (g_icmp != INVALID_SOCKET)
        return PLAT_BADSOCK;      /* one per process, like nat.c uses it */
    s = udp_socket(INADDR_LOOPBACK, 0, &g_icmp_port);
    if (s == INVALID_SOCKET)
        return PLAT_BADSOCK;
    g_icmp = s;
    return (plat_sock)s;
}

/* An ICMP echo request (type 8) from nat.c: send it in a worker thread. */
static long icmp_send(const uint8_t *p, size_t n, uint32_t ip)
{
    ping_job *j;
    HANDLE th;
    if (n < 8 || p[0] != 8 || n - 8 > sizeof j->data)
        return PLAT_ERR;
    if (InterlockedIncrement(&g_inflight) > PING_MAX_INFLIGHT) {
        InterlockedDecrement(&g_inflight);
        return PLAT_AGAIN;
    }
    j = malloc(sizeof *j);
    if (!j) {
        InterlockedDecrement(&g_inflight);
        return PLAT_ERR;
    }
    j->dst = ip;
    j->port = g_icmp_port;
    j->id = (uint16_t)(p[4] << 8 | p[5]);
    j->seq = (uint16_t)(p[6] << 8 | p[7]);
    j->n = n - 8;
    memcpy(j->data, p + 8, j->n);
    th = CreateThread(NULL, 64 * 1024, ping_thread, j, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!th) {
        free(j);
        InterlockedDecrement(&g_inflight);
        return PLAT_ERR;
    }
    CloseHandle(th);
    return (long)n;
}

static long icmp_recv(void *p, size_t n, uint32_t *ip, uint16_t *port)
{
    uint8_t msg[4 + 8 + 1472];
    struct sockaddr_in sa;
    int len = sizeof sa;
    int r = recvfrom(g_icmp, (char *)msg, sizeof msg, 0, (struct sockaddr *)&sa, &len);
    long k;
    if (r < 0)
        return ret(r, 1);
    /* only our own worker threads may talk to this socket */
    if (r < 12 || sa.sin_addr.s_addr != htonl(INADDR_LOOPBACK))
        return PLAT_AGAIN;
    *ip = (uint32_t)msg[0] << 24 | (uint32_t)msg[1] << 16 | (uint32_t)msg[2] << 8 | msg[3];
    *port = 0;
    k = r - 4;
    if ((size_t)k > n)
        k = (long)n;
    memcpy(p, msg + 4, (size_t)k);
    return k;
}

/* ------------------------------------------------------------ I/O */

long plat_send(plat_sock s, const void *p, size_t n)
{
    if (n > 0x7fffffff)
        n = 0x7fffffff;
    return ret(send((SOCKET)s, p, (int)n, 0), 0);
}

long plat_recv(plat_sock s, void *p, size_t n)
{
    if (n > 0x7fffffff)
        n = 0x7fffffff;
    return ret(recv((SOCKET)s, p, (int)n, 0), 0);
}

long plat_sendto(plat_sock s, const void *p, size_t n, uint32_t ip, uint16_t port)
{
    struct sockaddr_in sa;
    if ((SOCKET)s == g_icmp)
        return icmp_send(p, n, ip);
    if (n > 65535)
        return PLAT_ERR;
    mkaddr(&sa, ip, port);
    return ret(sendto((SOCKET)s, p, (int)n, 0, (struct sockaddr *)&sa, sizeof sa), 1);
}

long plat_recvfrom(plat_sock s, void *p, size_t n, uint32_t *ip, uint16_t *port)
{
    struct sockaddr_in sa;
    int len = sizeof sa, r;
    if ((SOCKET)s == g_icmp)
        return icmp_recv(p, n, ip, port);
    if (n > 65535)
        n = 65535;
    memset(&sa, 0, sizeof sa);
    r = recvfrom((SOCKET)s, p, (int)n, 0, (struct sockaddr *)&sa, &len);
    if (r >= 0) {
        *ip = ntohl(sa.sin_addr.s_addr);
        *port = ntohs(sa.sin_port);
    }
    return ret(r, 1);
}

void plat_shutdown_wr(plat_sock s)
{
    shutdown((SOCKET)s, SD_SEND);
}

void plat_close(plat_sock s)
{
    if (s == PLAT_BADSOCK)
        return;
    if ((SOCKET)s == g_icmp)
        g_icmp = INVALID_SOCKET;
    closesocket((SOCKET)s);
}

/* ------------------------------------------------------------ serial */

#define SERIAL_QUEUE 4096

struct plat_serial {
    HANDLE h;
    SOCKET sock;                    /* plat_serial_from_sock, else INVALID_SOCKET */
    int (*carrier)(void *ctx);
    void *ctx;
    /* Writes are overlapped and never cancelled: one at a time from our own
     * buffer, the call loop goes on while it is out. (XP's usbser.sys - USB
     * modems - jammed for good after write timeouts cancelled transfers.) */
    OVERLAPPED wov, rov;
    int wbusy;
    DWORD wlen;
    uint64_t wsince;
    uint8_t wbuf[SERIAL_QUEUE];
    DWORD dbg_err, dbg_put;              /* the last write, for plat_serial_detail */
};

/* No socketpair() on Windows: a loopback TCP connection does the same job. */
int plat_sockpair(plat_sock out[2])
{
    struct sockaddr_in sa;
    int len = sizeof sa;
    BOOL one = TRUE;
    SOCKET ls, a = INVALID_SOCKET, b = INVALID_SOCKET;
    ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET)
        return -1;
    mkaddr(&sa, 0x7f000001u, 0);
    if (bind(ls, (struct sockaddr *)&sa, sizeof sa) == SOCKET_ERROR || listen(ls, 1) == SOCKET_ERROR ||
        getsockname(ls, (struct sockaddr *)&sa, &len) == SOCKET_ERROR)
        goto fail;
    a = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (a == INVALID_SOCKET || connect(a, (struct sockaddr *)&sa, sizeof sa) == SOCKET_ERROR)
        goto fail;
    b = accept(ls, NULL, NULL);
    if (b == INVALID_SOCKET)
        goto fail;
    /* only our own connection may come in: check the peer is a's address */
    {
        struct sockaddr_in pa, la;
        int pl = sizeof pa, ll = sizeof la;
        if (getpeername(b, (struct sockaddr *)&pa, &pl) == SOCKET_ERROR ||
            getsockname(a, (struct sockaddr *)&la, &ll) == SOCKET_ERROR || pa.sin_port != la.sin_port)
            goto fail;
    }
    closesocket(ls);
    if (set_nonblock(a) < 0 || set_nonblock(b) < 0) {
        closesocket(a);
        closesocket(b);
        return -1;
    }
    setsockopt(a, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    setsockopt(b, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    out[0] = (plat_sock)a;
    out[1] = (plat_sock)b;
    return 0;
fail:
    closesocket(ls);
    if (a != INVALID_SOCKET)
        closesocket(a);
    if (b != INVALID_SOCKET)
        closesocket(b);
    return -1;
}

plat_serial *plat_serial_from_sock(plat_sock s, int (*carrier)(void *ctx), void *ctx)
{
    plat_serial *ser = calloc(1, sizeof *ser);
    if (!ser)
        return NULL;
    ser->h = INVALID_HANDLE_VALUE;
    ser->sock = (SOCKET)s;
    ser->carrier = carrier;
    ser->ctx = ctx;
    return ser;
}

static void win_error(char *err, size_t errlen, DWORD code)
{
    char msg[160] = "";
    size_t n;
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, code, 0, msg, sizeof msg, NULL);
    n = strlen(msg);
    while (n && (msg[n - 1] == '\r' || msg[n - 1] == '\n' || msg[n - 1] == '.'))
        msg[--n] = 0;
    snprintf(err, errlen, "%s (error %lu)", msg[0] ? msg : "Windows error", (unsigned long)code);
}

static int g_open_why;

int plat_serial_open_why(void)
{
    return g_open_why;
}

plat_serial *plat_serial_open(const char *path, unsigned baud, char *err, size_t errlen)
{
    char full[64];
    DCB dcb;
    COMMTIMEOUTS to;
    plat_serial *s;
    HANDLE h;

    /* "COM12" needs the \\.\ prefix; accept both */
    if (strncmp(path, "\\\\.\\", 4) == 0)
        snprintf(full, sizeof full, "%s", path);
    else
        snprintf(full, sizeof full, "\\\\.\\%s", path);
    /* share mode 0: nobody else can open it while we have it */
    h = CreateFileA(full, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    g_open_why = PLAT_OPEN_OTHER;
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        /* a COM port another program holds answers "access denied" on Windows */
        g_open_why = e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION ? PLAT_OPEN_BUSY
                   : e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? PLAT_OPEN_GONE
                   : PLAT_OPEN_OTHER;
        win_error(err, errlen, e);
        return NULL;
    }
    SetupComm(h, SERIAL_QUEUE, SERIAL_QUEUE);
    memset(&dcb, 0, sizeof dcb);
    dcb.DCBlength = sizeof dcb;
    if (!GetCommState(h, &dcb)) {
        win_error(err, errlen, GetLastError());
        CloseHandle(h);
        return NULL;
    }
    dcb.BaudRate = baud;
    dcb.fBinary = TRUE;
    dcb.fParity = FALSE;
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    /* like pppd without crtscts: no flow control, DTR and RTS on (DTR
     * drops when we close the port, which hangs up most modems) */
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDsrSensitivity = FALSE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    dcb.fNull = FALSE;
    dcb.fErrorChar = FALSE;
    dcb.fAbortOnError = FALSE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    if (!SetCommState(h, &dcb)) {
        /* some software modems refuse a setting that means nothing to them:
         * then only the speed, or else the port as it is */
        DWORD e = GetLastError();
        memset(&dcb, 0, sizeof dcb);
        dcb.DCBlength = sizeof dcb;
        if (!GetCommState(h, &dcb)) {
            win_error(err, errlen, e);
            CloseHandle(h);
            return NULL;
        }
        dcb.BaudRate = baud;
        SetCommState(h, &dcb);
        EscapeCommFunction(h, SETDTR);
        EscapeCommFunction(h, SETRTS);
    }
    /* reads return at once with what is there; writes have no time limit
     * (they are overlapped, see struct plat_serial) */
    memset(&to, 0, sizeof to);
    to.ReadIntervalTimeout = MAXDWORD;
    SetCommTimeouts(h, &to);
    PurgeComm(h, PURGE_RXCLEAR | PURGE_TXCLEAR | PURGE_RXABORT | PURGE_TXABORT);
    s = calloc(1, sizeof *s);
    if (!s) {
        snprintf(err, errlen, "out of memory");
        CloseHandle(h);
        return NULL;
    }
    s->h = h;
    s->sock = INVALID_SOCKET;
    s->wov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    s->rov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!s->wov.hEvent || !s->rov.hEvent) {
        snprintf(err, errlen, "out of system resources");
        plat_serial_close(s);
        return NULL;
    }
    return s;
}

/* 0 if the port is gone (unplugged) */
static int queues(plat_serial *s, DWORD *in, DWORD *out)
{
    COMSTAT st;
    DWORD errs = 0;
    memset(&st, 0, sizeof st);
    if (!ClearCommError(s->h, &errs, &st)) {
        *in = *out = 0;
        return 0;
    }
    *in = st.cbInQue;
    *out = st.cbOutQue;
    return 1;
}

long plat_serial_read(plat_serial *s, void *p, size_t n)
{
    DWORD got = 0;
    if (s->sock != INVALID_SOCKET) {
        long r = plat_recv((plat_sock)s->sock, p, n);
        return r == 0 ? PLAT_ERR : r;       /* the softmodem side went away */
    }
    /* only what is already there, so the read finishes at once (Wine keeps
     * an overlapped read waiting for data despite ReadIntervalTimeout) */
    {
        COMSTAT st;
        DWORD errs = 0;
        if (!ClearCommError(s->h, &errs, &st))
            return PLAT_ERR;            /* unplugged */
        if (!st.cbInQue)
            return PLAT_AGAIN;
        if (n > st.cbInQue)
            n = st.cbInQue;
    }
    if (n > 65536)
        n = 65536;
    ResetEvent(s->rov.hEvent);
    if (!ReadFile(s->h, p, (DWORD)n, &got, &s->rov)) {
        if (GetLastError() != ERROR_IO_PENDING)
            return PLAT_ERR;
        /* with ReadIntervalTimeout = MAXDWORD it returns at once anyway */
        if (!GetOverlappedResult(s->h, &s->rov, &got, TRUE))
            return PLAT_ERR;
    }
    return got ? (long)got : PLAT_AGAIN;
}

/* is the write that is out finished? (1 = free for the next one) */
static int write_done(plat_serial *s)
{
    DWORD put = 0;
    if (!s->wbusy)
        return 1;
    if (!GetOverlappedResult(s->h, &s->wov, &put, FALSE)) {
        DWORD e = GetLastError();
        if (e == ERROR_IO_INCOMPLETE)
            return 0;
        s->dbg_err = e;
    } else {
        s->dbg_err = 0;
    }
    s->dbg_put = put;
    s->wbusy = 0;
    return 1;
}

long plat_serial_write(plat_serial *s, const void *p, size_t n)
{
    DWORD put = 0;
    if (s->sock != INVALID_SOCKET)
        return plat_send((plat_sock)s->sock, p, n);
    if (!write_done(s))
        return PLAT_AGAIN;
    if (s->dbg_err && s->dbg_err != ERROR_OPERATION_ABORTED) {
        s->dbg_err = 0;
        return PLAT_ERR;            /* the last one failed: the port is gone */
    }
    if (n > sizeof s->wbuf)
        n = sizeof s->wbuf;
    memcpy(s->wbuf, p, n);
    s->wlen = (DWORD)n;
    ResetEvent(s->wov.hEvent);
    if (!WriteFile(s->h, s->wbuf, s->wlen, &put, &s->wov)) {
        if (GetLastError() != ERROR_IO_PENDING) {
            s->dbg_err = GetLastError();
            return PLAT_ERR;
        }
        s->wbusy = 1;
        s->wsince = plat_now_ms();
    }
    return (long)n;                 /* ours now: it goes out in the background */
}

/* Before the call (dial tone, AT commands); the same now that writes never
 * block. */
long plat_serial_write_wait(plat_serial *s, const void *p, size_t n)
{
    return plat_serial_write(s, p, n);
}

static const GUID PORTS_CLASS = {0x4D36E978, 0xE325, 0x11CE, {0xBF, 0xC1, 0x08, 0x00, 0x2B, 0xE1, 0x03, 0x18}};
static const GUID MODEM_CLASS = {0x4D36E96D, 0xE325, 0x11CE, {0xBF, 0xC1, 0x08, 0x00, 0x2B, 0xE1, 0x03, 0x18}};

/* Hardware IDs come as VID_05AC or (Windows XP) Vid_05ac: compare in capitals. */
static void capitals(char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (s[i] >= 'a' && s[i] <= 'z')
            s[i] = (char)(s[i] - 'a' + 'A');
}

static void reg_str(HKEY k, const char *name, char *out, size_t cap)
{
    DWORD type = 0, len = (DWORD)cap - 1;
    if (RegQueryValueExA(k, name, NULL, &type, (BYTE *)out, &len) != ERROR_SUCCESS || type != REG_SZ)
        len = 0;
    out[len < cap ? len : cap - 1] = 0;
}

/* Is needle in any string of the device's hardware or compatible IDs
 * (REG_MULTI_SZ: strings one after another, an empty one at the end)? */
static int dev_ids_have(HDEVINFO set, SP_DEVINFO_DATA *dd, const char *needle)
{
    static const DWORD props[] = { SPDRP_HARDWAREID, SPDRP_COMPATIBLEIDS };
    char ids[2048], *p;
    size_t k;
    for (k = 0; k < 2; k++) {
        memset(ids, 0, sizeof ids);
        if (!SetupDiGetDeviceRegistryPropertyA(set, dd, props[k], NULL, (BYTE *)ids, sizeof ids - 2, NULL))
            continue;
        capitals(ids, sizeof ids);
        for (p = ids; *p; p += strlen(p) + 1)
            if (strstr(p, needle))
                return 1;
    }
    return 0;
}

/* Modems that aren't on USB: every modem Windows has installed (PCI cards,
 * modems on a serial port, ISA ...), and PCI modem cards with no driver yet
 * (PCI class 07 03, "CC_0703" in the hardware ID). */
static int other_modems(plat_usb_modem *out, int max)
{
    HDEVINFO set;
    SP_DEVINFO_DATA dd;
    DWORD i;
    int n = 0, pass;
    for (pass = 0; pass < 2 && n < max; pass++) {
        set = pass == 0 ? SetupDiGetClassDevsA(&MODEM_CLASS, NULL, NULL, DIGCF_PRESENT)
                        : SetupDiGetClassDevsA(NULL, "PCI", NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
        if (set == INVALID_HANDLE_VALUE)
            continue;
        for (i = 0; n < max; i++) {
            char hw[512], drv[256], en[32] = "", *p;
            plat_usb_modem m;
            HKEY k;
            memset(&dd, 0, sizeof dd);
            dd.cbSize = sizeof dd;
            if (!SetupDiEnumDeviceInfo(set, i, &dd))
                break;
            memset(&m, 0, sizeof m);
            memset(hw, 0, sizeof hw);
            SetupDiGetDeviceRegistryPropertyA(set, &dd, SPDRP_HARDWAREID, NULL, (BYTE *)hw, sizeof hw - 2, NULL);
            capitals(hw, sizeof hw);
            SetupDiGetDeviceRegistryPropertyA(set, &dd, SPDRP_ENUMERATOR_NAME, NULL, (BYTE *)en, sizeof en - 1, NULL);
            m.has_driver = SetupDiGetDeviceRegistryPropertyA(set, &dd, SPDRP_DRIVER, NULL, (BYTE *)drv, sizeof drv, NULL);
            if (!_stricmp(en, "USB") || strstr(hw, "USB\\"))
                continue;                               /* listed with the USB ones */
            if (pass == 1 && (m.has_driver || !dev_ids_have(set, &dd, "CC_0703")))
                continue;                               /* installed ones came in pass 0 */
            if (!_stricmp(en, "PCI")) {
                snprintf(m.bus, sizeof m.bus, "PCI");
                if ((p = strstr(hw, "VEN_")) != NULL)
                    sscanf(p + 4, "%4x", &m.vid);
                if ((p = strstr(hw, "DEV_")) != NULL)
                    sscanf(p + 4, "%4x", &m.pid);
            }
            if (!SetupDiGetDeviceRegistryPropertyA(set, &dd, SPDRP_FRIENDLYNAME, NULL, (BYTE *)m.name, sizeof m.name - 1, NULL) &&
                !SetupDiGetDeviceRegistryPropertyA(set, &dd, SPDRP_DEVICEDESC, NULL, (BYTE *)m.name, sizeof m.name - 1, NULL))
                snprintf(m.name, sizeof m.name, "%s", m.bus[0] ? "PCI modem" : "Modem");
            if (m.has_driver &&
                (k = SetupDiOpenDevRegKey(set, &dd, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ)) != INVALID_HANDLE_VALUE) {
                reg_str(k, "AttachedTo", m.port, sizeof m.port);
                RegCloseKey(k);
            }
            if (m.port[0] && (p = strstr(m.name, " (COM")) != NULL)
                *p = 0;
            m.is_modem = 1;
            out[n++] = m;
        }
        SetupDiDestroyDeviceInfoList(set);
    }
    return n;
}

int plat_same_port(const char *a, const char *b)
{
    if (!strncmp(a, "\\\\.\\", 4))
        a += 4;
    if (!strncmp(b, "\\\\.\\", 4))
        b += 4;
    return !_stricmp(a, b);
}

/* Present USB devices (SetupAPI, XP and up): COM ports, modems, and anything
 * with no driver yet - a modem before its .inf is installed. */
int plat_usb_modems(plat_usb_modem *out, int max)
{
    HDEVINFO set = SetupDiGetClassDevsA(NULL, "USB", NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    SP_DEVINFO_DATA dd;
    DWORD i;
    int n = 0;
    if (set == INVALID_HANDLE_VALUE)
        return 0;
    for (i = 0; n < max; i++) {
        char hw[512], drv[256], *p;
        plat_usb_modem m;
        int known, ports, modem;
        memset(&dd, 0, sizeof dd);
        dd.cbSize = sizeof dd;
        if (!SetupDiEnumDeviceInfo(set, i, &dd))
            break;
        memset(&m, 0, sizeof m);
        memset(hw, 0, sizeof hw);
        if (!SetupDiGetDeviceRegistryPropertyA(set, &dd, SPDRP_HARDWAREID, NULL, (BYTE *)hw, sizeof hw - 2, NULL))
            continue;
        capitals(hw, sizeof hw);
        if (!(p = strstr(hw, "VID_")) || sscanf(p + 4, "%4x", &m.vid) != 1 || !(p = strstr(hw, "PID_")) ||
            sscanf(p + 4, "%4x", &m.pid) != 1)
            continue;
        m.has_driver = SetupDiGetDeviceRegistryPropertyA(set, &dd, SPDRP_DRIVER, NULL, (BYTE *)drv, sizeof drv, NULL);
        ports = IsEqualGUID(&dd.ClassGuid, &PORTS_CLASS);
        modem = IsEqualGUID(&dd.ClassGuid, &MODEM_CLASS);
        known = m.vid == 0x05ac && m.pid == 0x1401;        /* Apple USB Modem */
        if (!(ports || modem || known || !m.has_driver))
            continue;
        if (!SetupDiGetDeviceRegistryPropertyA(set, &dd, SPDRP_FRIENDLYNAME, NULL, (BYTE *)m.name, sizeof m.name - 1, NULL) &&
            !SetupDiGetDeviceRegistryPropertyA(set, &dd, SPDRP_DEVICEDESC, NULL, (BYTE *)m.name, sizeof m.name - 1, NULL))
            snprintf(m.name, sizeof m.name, "USB device");
        if (m.has_driver) {
            HKEY k = SetupDiOpenDevRegKey(set, &dd, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
            if (k != INVALID_HANDLE_VALUE) {
                reg_str(k, "PortName", m.port, sizeof m.port);          /* COM ports */
                RegCloseKey(k);
            }
            if (!m.port[0] && (k = SetupDiOpenDevRegKey(set, &dd, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ)) !=
                                  INVALID_HANDLE_VALUE) {
                reg_str(k, "AttachedTo", m.port, sizeof m.port);        /* modems */
                RegCloseKey(k);
            }
        }
        /* "Lenovo USB Modem (COM3)": the port is shown on its own */
        if (m.port[0] && (p = strstr(m.name, " (COM")) != NULL)
            *p = 0;
        snprintf(m.bus, sizeof m.bus, "USB");
        m.is_modem = modem || known || dev_ids_have(set, &dd, "CLASS_02&SUBCLASS_02");  /* CDC modem */
        out[n++] = m;
    }
    SetupDiDestroyDeviceInfoList(set);
    return n + other_modems(out + n, max - n);
}

const char *plat_serial_detail(plat_serial *s, char *buf, size_t n)
{
    if (s->sock != INVALID_SOCKET)
        snprintf(buf, n, "softmodem link");
    else
        snprintf(buf, n, "a %lu-byte write unfinished for %lu ms; the one before sent %lu bytes, error %lu",
                 s->wbusy ? (unsigned long)s->wlen : 0UL,
                 s->wbusy ? (unsigned long)(plat_now_ms() - s->wsince) : 0UL, (unsigned long)s->dbg_put,
                 (unsigned long)s->dbg_err);
    return buf;
}

int plat_serial_carrier(plat_serial *s)
{
    DWORD st = 0;
    if (s->sock != INVALID_SOCKET)
        return s->carrier ? s->carrier(s->ctx) : -1;
    if (!GetCommModemStatus(s->h, &st))
        return -1;
    return (st & MS_RLSD_ON) ? 1 : 0;
}

void plat_serial_flush_input(plat_serial *s)
{
    if (s->sock != INVALID_SOCKET) {
        char junk[512];
        while (recv(s->sock, junk, sizeof junk, 0) > 0)
            ;
        return;
    }
    PurgeComm(s->h, PURGE_RXCLEAR);
}

void plat_serial_close(plat_serial *s)
{
    if (!s)
        return;
    if (s->sock != INVALID_SOCKET) {
        closesocket(s->sock);
    } else {
        if (s->wbusy) {         /* let it finish (the hang-up); our buffer must outlive it */
            DWORD d;
            if (WaitForSingleObject(s->wov.hEvent, 2000) != WAIT_OBJECT_0)
                CancelIo(s->h);
            GetOverlappedResult(s->h, &s->wov, &d, TRUE);
        }
        CloseHandle(s->h);
        if (s->wov.hEvent)
            CloseHandle(s->wov.hEvent);
        if (s->rov.hEvent)
            CloseHandle(s->rov.hEvent);
    }
    free(s);
}

/* ------------------------------------------------------------ waiting */

static int serial_ready(plat_serial *ser, int want)
{
    DWORD in, out;
    int got = 0;
    int there = queues(ser, &in, &out);
    if ((want & PLAT_READ) && (in || !there))       /* gone: the read says so */
        got |= PLAT_READ;
    (void)out;
    if ((want & PLAT_WRITE) && write_done(ser))
        got |= PLAT_WRITE;
    return got;
}

/* select() on the sockets; returns ready count, fills e[].got */
static int select_socks(plat_pollent *e, size_t n, int timeout_ms)
{
    fd_set rd, wr, ex;          /* not static: two threads wait at the same time (26 KB) */
    struct timeval tv;
    size_t i;
    int r, any = 0, ready = 0;

    FD_ZERO(&rd);
    FD_ZERO(&wr);
    FD_ZERO(&ex);
    for (i = 0; i < n && i < FD_SETSIZE; i++) {
        e[i].got = 0;
        if (e[i].want & PLAT_READ) {
            FD_SET((SOCKET)e[i].s, &rd);
            any = 1;
        }
        if (e[i].want & PLAT_WRITE) {
            FD_SET((SOCKET)e[i].s, &wr);
            /* a failed non-blocking connect shows up here, not as writable */
            FD_SET((SOCKET)e[i].s, &ex);
            any = 1;
        }
    }
    if (!any) {
        if (timeout_ms > 0)
            Sleep((DWORD)timeout_ms);
        return 0;
    }
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    r = select(0, &rd, &wr, &ex, timeout_ms < 0 ? NULL : &tv);
    if (r <= 0)
        return r < 0 ? -1 : 0;
    for (i = 0; i < n && i < FD_SETSIZE; i++) {
        SOCKET s = (SOCKET)e[i].s;
        if (FD_ISSET(s, &rd))
            e[i].got |= PLAT_READ;
        if (FD_ISSET(s, &wr))
            e[i].got |= PLAT_WRITE;
        if (FD_ISSET(s, &ex))
            e[i].got |= PLAT_READ | PLAT_WRITE;
        if (e[i].got)
            ready++;
    }
    return ready;
}

int plat_poll_serial(plat_pollent *e, size_t n, plat_serial *ser, int ser_want,
                     int *ser_got, int timeout_ms)
{
    uint64_t end;
    if (ser_got)
        *ser_got = 0;
    if (!ser)
        return select_socks(e, n, timeout_ms);
    if (ser->sock != INVALID_SOCKET) {
        /* a socket "serial port" joins select() like any other socket */
        static plat_pollent all[FD_SETSIZE];
        int r;
        if (n > FD_SETSIZE - 1)
            n = FD_SETSIZE - 1;
        memcpy(all, e, n * sizeof *e);
        all[n].s = (plat_sock)ser->sock;
        all[n].want = ser_want;
        r = select_socks(all, n + 1, timeout_ms);
        memcpy(e, all, n * sizeof *e);
        if (ser_got)
            *ser_got = all[n].got;
        return r;
    }
    /* the COM port can't join select(): check it every millisecond */
    end = plat_now_ms() + (uint64_t)(timeout_ms < 0 ? 0 : timeout_ms);
    for (;;) {
        int sg = serial_ready(ser, ser_want);
        uint64_t now = plat_now_ms();
        int slice = sg || now >= end ? 0 : 1;
        int r = select_socks(e, n, slice);
        if (r < 0)
            return -1;
        if (sg || r > 0 || now >= end) {
            if (ser_got)
                *ser_got = sg;
            return r + (sg ? 1 : 0);
        }
    }
}

int plat_poll(plat_pollent *e, size_t n, int timeout_ms)
{
    return plat_poll_serial(e, n, NULL, 0, NULL, timeout_ms);
}

/* ------------------------------------------------------------ stopping */

static volatile LONG g_stop;

static BOOL WINAPI on_console(DWORD ev)
{
    (void)ev;
    InterlockedExchange(&g_stop, 1);
    return TRUE;   /* we clean up (hang up the modem) and exit ourselves */
}

static volatile LONG g_dead_sites;
static volatile LONG g_vmu_2d;
static volatile LONG g_vmu_blue;
static volatile LONG g_line_test;

void plat_set_line_test(int kind)
{
    InterlockedExchange(&g_line_test, kind);
}

int plat_take_line_test(void)
{
    return (int)InterlockedExchange(&g_line_test, 0);
}

/* "dead-sites 1" / "dead-sites 0" on stdin (the GUI's live switch) */
void plat_set_dead_sites(int on)
{
    InterlockedExchange(&g_dead_sites, on);
}

int plat_dead_sites(void)
{
    return InterlockedCompareExchange(&g_dead_sites, 0, 0) != 0;
}

void plat_set_vmu_2d(int on)
{
    InterlockedExchange(&g_vmu_2d, on);
}

int plat_vmu_2d(void)
{
    return InterlockedCompareExchange(&g_vmu_2d, 0, 0) != 0;
}

void plat_set_vmu_blue(int on)
{
    InterlockedExchange(&g_vmu_blue, on);
}

int plat_vmu_blue(void)
{
    return InterlockedCompareExchange(&g_vmu_blue, 0, 0) != 0;
}

static DWORD WINAPI stdin_reader(LPVOID arg)
{
    char line[256];
    (void)arg;
    while (fgets(line, sizeof line, stdin)) {
        if (strncmp(line, "stop", 4) == 0)
            break;
        if (strncmp(line, "dead-sites ", 11) == 0)
            plat_set_dead_sites(line[11] == '1');
        if (strncmp(line, "vmu-2d ", 7) == 0)
            plat_set_vmu_2d(line[7] == '1');
        if (strncmp(line, "vmu-blue ", 9) == 0)
            plat_set_vmu_blue(line[9] == '1');
        if (strncmp(line, "line-test ", 10) == 0)
            plat_set_line_test(strncmp(line + 10, "retrain", 7) == 0 ? 2 : 1);
    }
    InterlockedExchange(&g_stop, 1);
    return 0;
}

void plat_stop_watch(int watch_stdin)
{
    SetConsoleCtrlHandler(on_console, TRUE);
    if (watch_stdin) {
        HANDLE th = CreateThread(NULL, 64 * 1024, stdin_reader, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
        if (th)
            CloseHandle(th);
    }
}

int plat_stop_requested(void)
{
    return InterlockedCompareExchange(&g_stop, 0, 0) != 0;
}

void plat_request_stop(void)
{
    InterlockedExchange(&g_stop, 1);
}

void plat_stop_clear(void)
{
    InterlockedExchange(&g_stop, 0);
}

/* ---- files (ANSI names: save files are plain ASCII names) ---- */

/* A path in our narrow code page. That's UTF-8 on Windows 10 (1903) and later (port/win/
 * utf8.manifest); an older Windows may have no characters for it: its short 8.3 name then. */
#define PATHB 1024

static int narrow(const WCHAR *w, char *out, size_t cap)
{
    BOOL lossy = FALSE;
    int utf8 = GetACP() == CP_UTF8;
    int n = WideCharToMultiByte(CP_ACP, utf8 ? 0 : WC_NO_BEST_FIT_CHARS, w, -1, out, (int)cap, NULL, utf8 ? NULL : &lossy);
    return n > 0 && !lossy ? 0 : -1;
}

static int narrow_path(const WCHAR *w, char *out, size_t cap)
{
    WCHAR s[PATHB];
    DWORD n;
    if (narrow(w, out, cap) == 0)
        return 0;
    n = GetShortPathNameW(w, s, PATHB);
    return n && n < PATHB ? narrow(s, out, cap) : -1;
}

/* this program's own file */
static int exe_path(char *out, size_t cap)
{
    WCHAR w[PATHB];
    DWORD n = GetModuleFileNameW(NULL, w, PATHB);
    return n && n < PATHB ? narrow_path(w, out, cap) : -1;
}

/* a folder from the environment (LOCALAPPDATA ...) */
static int env_path(const WCHAR *name, char *out, size_t cap)
{
    WCHAR w[PATHB];
    DWORD n = GetEnvironmentVariableW(name, w, PATHB);
    return n && n < PATHB ? narrow_path(w, out, cap) : -1;
}

int plat_mkdir(const char *path)
{
    DWORD a;
    if (CreateDirectoryA(path, NULL))
        return 0;
    a = GetFileAttributesA(path);
    return (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) ? 0 : -1;
}

int plat_mkdirs(const char *path)
{
    char p[1024];
    size_t i;
    int n = snprintf(p, sizeof p, "%s", path);
    if (n < 0 || (size_t)n >= sizeof p)
        return -1;
    for (i = 1; p[i]; i++) {
        if ((p[i] == '/' || p[i] == '\\') && !(i == 2 && p[1] == ':')) {    /* not C:\ */
            char c = p[i];
            p[i] = 0;
            plat_mkdir(p);
            p[i] = c;
        }
    }
    return plat_mkdir(p);
}

int plat_rmdir(const char *path)
{
    return RemoveDirectoryA(path) ? 0 : -1;
}

int plat_list_dir(const char *dir, void (*fn)(void *ctx, const char *name), void *ctx)
{
    char pat[PATHB + 4];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    DWORD err;
    if (snprintf(pat, sizeof pat, "%s\\*", dir) >= (int)sizeof pat)
        return -1;
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND ? 0 : -1;
    do {
        if (strcmp(fd.cFileName, ".") && strcmp(fd.cFileName, ".."))
            fn(ctx, fd.cFileName);
    } while (FindNextFileA(h, &fd));
    err = GetLastError();       /* no more files, or it broke off part way */
    FindClose(h);
    return err == ERROR_NO_MORE_FILES ? 0 : -1;
}

int plat_replace_file(const char *from, const char *to)
{
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
}

struct plat_lock {
    HANDLE h;
};

plat_lock *plat_lock_file(const char *path, int *busy)
{
    plat_lock *l = malloc(sizeof *l);
    *busy = 0;
    if (!l)
        return NULL;
    /* others may read our note, but not open it to write: that is the lock */
    l->h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (l->h == INVALID_HANDLE_VALUE) {
        *busy = GetLastError() == ERROR_SHARING_VIOLATION;
        free(l);
        return NULL;
    }
    return l;
}

int plat_lock_note(plat_lock *l, const char *note)
{
    DWORD n = (DWORD)strlen(note), done = 0;
    if (SetFilePointer(l->h, 0, NULL, FILE_BEGIN) != 0 || !SetEndOfFile(l->h))
        return -1;
    return WriteFile(l->h, note, n, &done, NULL) && done == n ? 0 : -1;
}

void plat_lock_free(plat_lock *l)
{
    if (!l)
        return;
    plat_lock_note(l, "");
    CloseHandle(l->h);
    free(l);
}

int64_t plat_file_mtime(const char *path)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    uint64_t t;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &a))
        return -1;
    t = (uint64_t)a.ftLastWriteTime.dwHighDateTime << 32 | a.ftLastWriteTime.dwLowDateTime;
    return (int64_t)(t / 10000000u) - 11644473600LL;   /* 1601 -> 1970 */
}

int plat_is_link(const char *path)
{
    DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT);
}

/* ---- for the HTTPS client ---- */

size_t plat_system_dns(uint32_t *out, size_t max)
{
    ULONG len = 0;
    FIXED_INFO *fi;
    IP_ADDR_STRING *a;
    size_t n = 0;
    if (GetNetworkParams(NULL, &len) != ERROR_BUFFER_OVERFLOW || !len)
        return 0;
    fi = malloc(len);
    if (!fi)
        return 0;
    if (GetNetworkParams(fi, &len) == NO_ERROR) {
        for (a = &fi->DnsServerList; a && n < max; a = a->Next) {
            unsigned long v = inet_addr(a->IpAddress.String);
            if (v != INADDR_NONE && v != 0)
                out[n++] = ntohl(v);
        }
    }
    free(fi);
    return n;
}

/* cacert.pem next to the program (the package ships one): Windows XP's root
 * store is too old for today's sites (no Let's Encrypt, ...) */
static int bundled_certs(void (*fn)(void *ctx, const uint8_t *data, size_t n), void *ctx)
{
    char path[PATHB + 16], *slash;
    FILE *f;
    long sz = -1;
    uint8_t *buf = NULL;
    int got = 0;
    if (exe_path(path, PATHB) != 0 || !(slash = strrchr(path, '\\')))
        return 0;
    strcpy(slash + 1, "cacert.pem");
    if (!(f = fopen(path, "rb")))
        return 0;
    if (fseek(f, 0, SEEK_END) == 0 && (sz = ftell(f)) > 0 && sz < (8L << 20) && fseek(f, 0, SEEK_SET) == 0 &&
        (buf = malloc((size_t)sz + 1)) && fread(buf, 1, (size_t)sz, f) == (size_t)sz) {
        buf[sz] = 0;
        fn(ctx, buf, (size_t)sz + 1);       /* PEM: the parser wants the closing 0 */
        got = 1;
    }
    free(buf);
    fclose(f);
    return got;
}

int plat_ca_certs(void (*fn)(void *ctx, const uint8_t *data, size_t n), void *ctx)
{
    HCERTSTORE st = CertOpenSystemStoreA(0, "ROOT");
    PCCERT_CONTEXT c = NULL;
    int n = 0;
    if (!st)
        return bundled_certs(fn, ctx);
    while ((c = CertEnumCertificatesInStore(st, c)) != NULL) {
        if (c->dwCertEncodingType & X509_ASN_ENCODING) {
            fn(ctx, c->pbCertEncoded, c->cbCertEncoded);
            n++;
        }
    }
    CertCloseStore(st, 0);
    return n + bundled_certs(fn, ctx);
}

/* Python's uuid.getnode() on Windows takes the node of UuidCreateSequential
 * (a network adapter's MAC); do the same. */
int plat_mac(uint8_t out[6])
{
    UUID u;
    if (UuidCreateSequential(&u) == RPC_S_OK) {   /* RPC_S_UUID_LOCAL_ONLY = no adapter */
        memcpy(out, u.Data4 + 2, 6);
        if (out[0] | out[1] | out[2] | out[3] | out[4] | out[5])
            return 0;
    }
    {   /* XP can say "local only" with a network card there: the first
         * Ethernet adapter's address (the one UuidCreateSequential would use) */
        ULONG len = 0;
        IP_ADAPTER_INFO *list, *a;
        int ok = -1;
        if (GetAdaptersInfo(NULL, &len) != ERROR_BUFFER_OVERFLOW || !len || !(list = malloc(len)))
            return -1;
        if (GetAdaptersInfo(list, &len) == NO_ERROR)
            for (a = list; a && ok != 0; a = a->Next)
                if (a->Type == MIB_IF_TYPE_ETHERNET && a->AddressLength == 6) {
                    memcpy(out, a->Address, 6);
                    ok = (out[0] | out[1] | out[2] | out[3] | out[4] | out[5]) ? 0 : -1;
                }
        free(list);
        return ok;
    }
}

int plat_lans(plat_lan *out, int max)
{
    ULONG len = 0;
    IP_ADAPTER_INFO *list, *a;
    int n = 0;
    if (GetAdaptersInfo(NULL, &len) != ERROR_BUFFER_OVERFLOW || !len || !(list = malloc(len)))
        return 0;
    if (GetAdaptersInfo(list, &len) == NO_ERROR)
        for (a = list; a; a = a->Next) {
            const IP_ADDR_STRING *s;
            if (a->Type != MIB_IF_TYPE_ETHERNET && a->Type != 71)      /* 71 = Wi-Fi (Vista+) */
                continue;
            {
                MIB_IFROW row;
                memset(&row, 0, sizeof row);
                row.dwIndex = a->Index;
                if (GetIfEntry(&row) == NO_ERROR && row.dwOperStatus <= MIB_IF_OPER_STATUS_DISCONNECTED)
                    continue;       /* cable out, turned off */
            }
            for (s = &a->IpAddressList; s && n < max; s = s->Next) {
                unsigned long ip = inet_addr(s->IpAddress.String), mask = inet_addr(s->IpMask.String);
                if (ip == INADDR_NONE || !ip)       /* 0.0.0.0 = not connected */
                    continue;
                out[n].ip = ntohl(ip);
                out[n++].mask = ntohl(mask);        /* 255.255.255.255 is INADDR_NONE: fine */
            }
        }
    free(list);
    return n;
}

/* The search asks this about up to 1000 addresses in a row: keep the table for
 * a moment. Several threads can ask. */
int plat_arp_mac(uint32_t ip, uint8_t mac[6])
{
    static volatile LONG busy;
    static MIB_IPNETTABLE *t;
    static uint64_t t_at;
    uint64_t now = plat_now_ms();
    DWORD k;
    int ok = -1;
    while (InterlockedExchange(&busy, 1))
        Sleep(1);
    if (!t || now - t_at > 300) {
        ULONG len = 0;
        free(t);
        t = NULL;
        if (GetIpNetTable(NULL, &len, FALSE) == ERROR_INSUFFICIENT_BUFFER && len && (t = malloc(len += 4096)) != NULL &&
            GetIpNetTable(t, &len, FALSE) != NO_ERROR) {
            free(t);
            t = NULL;
        }
        t_at = plat_now_ms();
    }
    for (k = 0; t && k < t->dwNumEntries && ok != 0; k++)
        if (t->table[k].dwAddr == htonl(ip) && t->table[k].dwPhysAddrLen == 6 &&
            t->table[k].dwType != MIB_IPNET_TYPE_INVALID) {
            const BYTE *m = t->table[k].bPhysAddr;
            if (!(m[0] | m[1] | m[2] | m[3] | m[4] | m[5]))
                continue;       /* asked, nobody answered */
            memcpy(mac, m, 6);
            ok = 0;
        }
    InterlockedExchange(&busy, 0);
    return ok;
}

/* ------------------------------------------------------------ the GUI backend */

#include <shellapi.h>

plat_sock plat_tcp_listen_local(uint16_t port, uint16_t *bound)
{
    return plat_tcp_listen_on(0x7f000001u, port, bound);
}

plat_sock plat_tcp_listen_on(uint32_t ip, uint16_t port, uint16_t *bound)
{
    struct sockaddr_in sa;
    int len = sizeof sa;
    BOOL excl = TRUE;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET)
        return PLAT_BADSOCK;
    SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&excl, sizeof excl);
    mkaddr(&sa, ip, port);
    if (set_nonblock(s) < 0 || bind(s, (struct sockaddr *)&sa, sizeof sa) == SOCKET_ERROR ||
        listen(s, 16) == SOCKET_ERROR || getsockname(s, (struct sockaddr *)&sa, &len) == SOCKET_ERROR) {
        closesocket(s);
        return PLAT_BADSOCK;
    }
    if (bound)
        *bound = ntohs(sa.sin_port);
    return (plat_sock)s;
}

struct plat_mutex {
    CRITICAL_SECTION cs;
};

plat_mutex *plat_mutex_new(void)
{
    plat_mutex *m = calloc(1, sizeof *m);
    if (m)
        InitializeCriticalSection(&m->cs);
    return m;
}

void plat_mutex_lock(plat_mutex *m) { EnterCriticalSection(&m->cs); }
void plat_mutex_unlock(plat_mutex *m) { LeaveCriticalSection(&m->cs); }

void plat_mutex_free(plat_mutex *m)
{
    if (!m)
        return;
    DeleteCriticalSection(&m->cs);
    free(m);
}

struct plat_proc {
    HANDLE proc;
    HANDLE in, out;     /* our ends; NULL = none */
};

static int find_program_w(const char *name, char *out, DWORD cap)
{
    DWORD n;
    if (strchr(name, '\\') || strchr(name, '/') || strchr(name, ':')) {
        DWORD a = GetFileAttributesA(name);
        if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY) || strlen(name) >= cap)
            return -1;
        strcpy(out, name);
        return 0;
    }
    n = SearchPathA(NULL, name, ".exe", cap, out, NULL);
    return n > 0 && n < cap ? 0 : -1;
}

int plat_have_program(const char *name)
{
    char path[PATHB];
    return find_program_w(name, path, sizeof path) == 0;
}

/* One argument quoted the way the C runtime's command line splitter reads it. */
static void quote_arg(char **o, char *end, const char *a)
{
    char *p = *o;
    int need = !*a || strpbrk(a, " \t\n\v\"") != NULL;
    if (need && p < end)
        *p++ = '"';
    while (*a && p < end) {
        size_t bs = 0;
        while (a[bs] == '\\')
            bs++;
        if (!a[bs]) {                    /* backslashes at the end: double them before the quote */
            size_t i;
            for (i = 0; i < (need ? 2 * bs : bs) && p < end; i++)
                *p++ = '\\';
            a += bs;
            break;
        }
        if (a[bs] == '"') {
            size_t i;
            for (i = 0; i < 2 * bs + 1 && p < end; i++)
                *p++ = '\\';
            if (p < end)
                *p++ = '"';
            a += bs + 1;
            continue;
        }
        {
            size_t i;
            for (i = 0; i <= bs && p < end; i++)
                *p++ = a[i];
            a += bs + 1;
        }
    }
    if (need && p < end)
        *p++ = '"';
    *o = p;
}

/* Our environment + extra entries (same name: the extra one wins), as the
 * block CreateProcessA takes. */
static char *env_block(const char *const *extra)
{
    char *cur = GetEnvironmentStringsA(), *e, *blk, *w;
    size_t total = 1, k = 0, i;
    if (!cur)
        return NULL;
    for (e = cur; *e; e += strlen(e) + 1)
        total += strlen(e) + 1;
    while (extra && extra[k]) {
        total += strlen(extra[k]) + 1;
        k++;
    }
    blk = malloc(total + 1);
    if (!blk) {
        FreeEnvironmentStringsA(cur);
        return NULL;
    }
    w = blk;
    for (e = cur; *e; e += strlen(e) + 1) {
        size_t nl = strcspn(e, "=");
        int dup = 0;
        if (nl == 0)                    /* "=C:=C:\..." drive entries */
            nl = 1 + strcspn(e + 1, "=");
        for (i = 0; i < k; i++)
            if (_strnicmp(extra[i], e, nl) == 0 && extra[i][nl] == '=')
                dup = 1;
        if (!dup) {
            strcpy(w, e);
            w += strlen(e) + 1;
        }
    }
    for (i = 0; i < k; i++) {
        strcpy(w, extra[i]);
        w += strlen(extra[i]) + 1;
    }
    *w = 0;
    FreeEnvironmentStringsA(cur);
    return blk;
}

/* Vista+: hand the child only its own pipe ends (PROC_THREAD_ATTRIBUTE_HANDLE_LIST),
 * so pipes and sockets of other children/threads never leak into it. XP: plain
 * inheritance. Loaded at run time (_WIN32_WINNT is XP's). */
typedef BOOL(WINAPI *init_attr_fn)(void *, DWORD, DWORD, SIZE_T *);
typedef BOOL(WINAPI *update_attr_fn)(void *, DWORD, DWORD_PTR, PVOID, SIZE_T, PVOID, SIZE_T *);
typedef void(WINAPI *delete_attr_fn)(void *);
#define DD_PROC_THREAD_ATTRIBUTE_HANDLE_LIST 0x20002
#define DD_EXTENDED_STARTUPINFO_PRESENT 0x00080000

typedef struct {
    STARTUPINFOA StartupInfo;
    void *lpAttributeList;
} dd_startupinfoex;

plat_proc *plat_proc_start(const char *const *argv, const char *const *env, int pipes,
                           char *err, size_t errlen)
{
    static init_attr_fn init_attr;
    static update_attr_fn update_attr;
    static delete_attr_fn delete_attr;
    static int looked;
    char path[PATHB], *cmd = NULL, *o, *envb = NULL;
    size_t cmdcap = 32768, i;
    HANDLE in_r = NULL, in_w = NULL, out_r = NULL, out_w = NULL;
    SECURITY_ATTRIBUTES sa;
    dd_startupinfoex si;
    PROCESS_INFORMATION pi;
    void *attrs = NULL;
    DWORD flags = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP;
    plat_proc *p = NULL;
    BOOL ok;

    if (err && errlen)
        err[0] = 0;
    if (!looked) {
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        looked = 1;
        if (k32) {
            init_attr = (init_attr_fn)(void (*)(void))GetProcAddress(k32, "InitializeProcThreadAttributeList");
            update_attr = (update_attr_fn)(void (*)(void))GetProcAddress(k32, "UpdateProcThreadAttribute");
            delete_attr = (delete_attr_fn)(void (*)(void))GetProcAddress(k32, "DeleteProcThreadAttributeList");
        }
    }
    if (!argv || !argv[0] || find_program_w(argv[0], path, sizeof path) != 0) {
        if (err && errlen)
            snprintf(err, errlen, "%s: not found", argv && argv[0] ? argv[0] : "?");
        return NULL;
    }
    cmd = malloc(cmdcap);
    p = calloc(1, sizeof *p);
    if (!cmd || !p)
        goto fail;
    o = cmd;
    quote_arg(&o, cmd + cmdcap - 2, path);
    for (i = 1; argv[i]; i++) {
        *o++ = ' ';
        quote_arg(&o, cmd + cmdcap - 2, argv[i]);
        if (o >= cmd + cmdcap - 2) {
            if (err && errlen)
                snprintf(err, errlen, "command line too long");
            goto fail;
        }
    }
    *o = 0;
    if (env && env[0] && !(envb = env_block(env)))
        goto fail;

    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si.StartupInfo;
    if (pipes) {
        sa.nLength = sizeof sa;
        sa.lpSecurityDescriptor = NULL;
        sa.bInheritHandle = TRUE;
        if (!CreatePipe(&in_r, &in_w, &sa, 0) || !CreatePipe(&out_r, &out_w, &sa, 0))
            goto fail;
        SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = in_r;
        si.StartupInfo.hStdOutput = out_w;
        si.StartupInfo.hStdError = out_w;
        if (init_attr && update_attr && delete_attr) {
            SIZE_T sz = 0;
            HANDLE list[2];
            list[0] = in_r;
            list[1] = out_w;
            init_attr(NULL, 1, 0, &sz);
            attrs = malloc(sz);
            if (attrs && init_attr(attrs, 1, 0, &sz) &&
                update_attr(attrs, 0, DD_PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list, sizeof list, NULL, NULL)) {
                si.StartupInfo.cb = sizeof si;
                si.lpAttributeList = attrs;
                flags |= DD_EXTENDED_STARTUPINFO_PRESENT;
            } else {
                free(attrs);
                attrs = NULL;
            }
        }
    }
    ok = CreateProcessA(path, cmd, NULL, NULL, pipes ? TRUE : FALSE, flags, envb, NULL,
                        &si.StartupInfo, &pi);
    if (attrs) {
        delete_attr(attrs);
        free(attrs);
    }
    if (!ok)
        goto fail;
    CloseHandle(pi.hThread);
    p->proc = pi.hProcess;
    if (pipes) {
        CloseHandle(in_r);
        CloseHandle(out_w);
        p->in = in_w;
        p->out = out_r;
    }
    free(cmd);
    free(envb);
    return p;

fail:
    if (err && errlen && !err[0])
        snprintf(err, errlen, "%s: can't start it (error %lu)", path, (unsigned long)GetLastError());
    if (in_r) CloseHandle(in_r);
    if (in_w) CloseHandle(in_w);
    if (out_r) CloseHandle(out_r);
    if (out_w) CloseHandle(out_w);
    free(cmd);
    free(envb);
    free(p);
    return NULL;
}

long plat_proc_read(plat_proc *p, void *buf, size_t n)
{
    DWORD got = 0;
    if (!p->out)
        return 0;
    if (n > 0x10000)
        n = 0x10000;
    if (!ReadFile(p->out, buf, (DWORD)n, &got, NULL))
        return GetLastError() == ERROR_BROKEN_PIPE ? 0 : -1;
    return (long)got;
}

long plat_proc_write(plat_proc *p, const void *buf, size_t n)
{
    size_t done = 0;
    if (!p->in)
        return -1;
    while (done < n) {
        DWORD put = 0;
        DWORD chunk = (DWORD)(n - done > 0x10000 ? 0x10000 : n - done);
        if (!WriteFile(p->in, (const char *)buf + done, chunk, &put, NULL))
            return -1;
        done += put;
    }
    return (long)done;
}

void plat_proc_close_stdin(plat_proc *p)
{
    if (p->in) {
        CloseHandle(p->in);
        p->in = NULL;
    }
}

int plat_proc_wait(plat_proc *p)
{
    DWORD code = (DWORD)-1;
    if (!p->proc)
        return -1;
    WaitForSingleObject(p->proc, INFINITE);
    GetExitCodeProcess(p->proc, &code);
    return (int)code;           /* the handle stays open until plat_proc_free (plat_proc_terminate may still use it) */
}

void plat_proc_terminate(plat_proc *p)
{
    if (p->proc)
        TerminateProcess(p->proc, 0);
}

void plat_proc_kill(plat_proc *p) { plat_proc_terminate(p); }

void plat_proc_show(plat_proc *p) { (void)p; }

void plat_proc_free(plat_proc *p)
{
    if (!p)
        return;
    plat_proc_close_stdin(p);
    if (p->out)
        CloseHandle(p->out);
    if (p->proc)
        CloseHandle(p->proc);
    free(p);
}

int plat_run_capture(const char *const *argv, char *out, size_t cap, unsigned timeout_ms)
{
    plat_proc *p = plat_proc_start(argv, NULL, 1, NULL, 0);
    uint64_t end = plat_now_ms() + timeout_ms;
    size_t len = 0;
    int code = -1;
    if (cap)
        out[0] = 0;
    if (!p)
        return -1;
    plat_proc_close_stdin(p);
    while (plat_now_ms() < end) {
        DWORD avail = 0;
        char tmp[512];
        if (!PeekNamedPipe(p->out, NULL, 0, NULL, &avail, NULL))
            break;                              /* output ended */
        if (!avail) {
            Sleep(10);
            continue;
        }
        {
            long r = plat_proc_read(p, tmp, avail < sizeof tmp ? avail : sizeof tmp);
            if (r <= 0)
                break;
            if (cap && len + 1 < cap) {
                size_t k = (size_t)r < cap - 1 - len ? (size_t)r : cap - 1 - len;
                memcpy(out + len, tmp, k);
                len += k;
                out[len] = 0;
            }
        }
    }
    {
        uint64_t now = plat_now_ms();
        DWORD left = now < end ? (DWORD)(end - now) : 0;
        if (WaitForSingleObject(p->proc, left) == WAIT_OBJECT_0) {
            code = plat_proc_wait(p);
        } else {
            TerminateProcess(p->proc, 1);
            plat_proc_wait(p);
            code = -1;
        }
    }
    plat_proc_free(p);
    return code;
}

int plat_exe_dir(char *out, size_t cap)
{
    char path[PATHB];
    char *slash;
    if (exe_path(path, sizeof path) != 0)
        return -1;
    slash = strrchr(path, '\\');
    if (!slash)
        return -1;
    *slash = 0;
    if (strlen(path) >= cap)
        return -1;
    strcpy(out, path);
    return 0;
}

int plat_open_folder(const char *path)
{
    /* Explorer itself, not ShellExecute: for a folder that asks every open window first (DDE)
     * and waits for the ones that are busy, which took many seconds on XP */
    char dir[PATHB], exe[PATHB], cmd[2 * PATHB + 8];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD a, n = GetFullPathNameA(path, sizeof dir, dir, NULL);
    UINT w = GetWindowsDirectoryA(exe, sizeof exe - 16);
    if (!n || n >= sizeof dir || !w || w >= sizeof exe - 16 || (a = GetFileAttributesA(dir)) == INVALID_FILE_ATTRIBUTES ||
        !(a & FILE_ATTRIBUTE_DIRECTORY))
        return -1;
    strcat(exe, "\\explorer.exe");
    snprintf(cmd, sizeof cmd, "\"%s\" \"%s\"", exe, dir);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    if (!CreateProcessA(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
        return -1;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}

int plat_open_url(const char *url)
{
    return (INT_PTR)ShellExecuteA(NULL, "open", url, NULL, NULL, SW_SHOWNORMAL) > 32 ? 0 : -1;
}

int plat_resolve_ipv4(const char *host, char *out, size_t cap)
{
    struct addrinfo hints, *res = NULL, *a;
    int ok = -1;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0)
        return -1;
    for (a = res; a && ok; a = a->ai_next)
        if (a->ai_family == AF_INET && a->ai_addr) {
            const uint8_t *b = (const uint8_t *)&((const struct sockaddr_in *)a->ai_addr)->sin_addr;
            snprintf(out, cap, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
            ok = 0;
        }
    freeaddrinfo(res);
    return ok;
}

/* ------------------------------------------------------------ Windows' firewall */

#define FW_POLICY "SYSTEM\\CurrentControlSet\\Services\\SharedAccess\\Parameters\\FirewallPolicy"

/* XP keeps a list of programs, Vista and later a list of rules */
static int fw_is_xp(void)
{
    return LOBYTE(LOWORD(GetVersion())) < 6;
}

int plat_firewall_rule(const char *rule, const char *exe, int proto)
{
    char tok[1024], val[PATHB];
    int action = 0, in = 0, active = 1, ours = 0, p = 0, limited = 0, prof = 0;
    while (*rule) {
        size_t n = strcspn(rule, "|");
        if (n < sizeof tok) {
            memcpy(tok, rule, n);
            tok[n] = 0;
            if (!lstrcmpiA(tok, "Action=Allow"))
                action = 1;
            else if (!lstrcmpiA(tok, "Action=Block"))
                action = 2;
            else if (!lstrcmpiA(tok, "Dir=In"))
                in = 1;
            else if (!lstrcmpiA(tok, "Active=FALSE"))
                active = 0;
            else if (!strncmp(tok, "Protocol=", 9))
                p = atoi(tok + 9);
            else if (!strncmp(tok, "Profile=", 8))
                prof |= !lstrcmpiA(tok + 8, "Public") ? 2 : 1;
            else if (!strncmp(tok, "App=", 4)) {
                DWORD k = ExpandEnvironmentStringsA(tok + 4, val, sizeof val);
                ours = k && k <= sizeof val && !lstrcmpiA(val, exe);
            } else if (!strncmp(tok, "LPort", 5) || !strncmp(tok, "RPort", 5) || !strncmp(tok, "RA", 2) ||
                       !strncmp(tok, "LA", 2) || !strncmp(tok, "IF", 2)) {
                limited = 1;            /* only some ports or addresses */
            }
        }
        rule += n;
        if (*rule)
            rule++;
    }
    if (!ours || !in || !active || !action || (p && p != proto && p != 256))
        return PLAT_FW_ASK;
    if (action == 2)
        return PLAT_FW_BLOCKED;
    if (limited)
        return PLAT_FW_ASK;
    return prof && !(prof & 2) ? PLAT_FW_PRIVATE : PLAT_FW_FINE;
}

static int fw_on(const char *profile)
{
    char path[300];
    HKEY k;
    DWORD v = 0, n = sizeof v, type;
    LONG r;
    snprintf(path, sizeof path, "%s\\%s", FW_POLICY, profile);
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &k) != ERROR_SUCCESS)
        return 0;
    r = RegQueryValueExA(k, "EnableFirewall", NULL, &type, (BYTE *)&v, &n);
    RegCloseKey(k);
    return r == ERROR_SUCCESS && type == REG_DWORD && v;
}

/* the worst of what the rules say; a block beats everything, as in Windows */
static int fw_state_of(HKEY k, const char *exe, int proto)
{
    int best = PLAT_FW_ASK;
    DWORD i;
    for (i = 0; i < 20000; i++) {
        char name[512], val[4096];
        DWORD nn = sizeof name, vn = sizeof val - 1, type;
        LONG r = RegEnumValueA(k, i, name, &nn, NULL, &type, (BYTE *)val, &vn);
        int st;
        if (r == ERROR_NO_MORE_ITEMS)
            break;
        if (r != ERROR_SUCCESS || type != REG_SZ)
            continue;
        val[vn] = 0;
        st = plat_firewall_rule(val, exe, proto);
        if (st == PLAT_FW_BLOCKED)
            return st;
        if (st < best)
            best = st;
    }
    return best;
}

/* XP: the value named after the program says "path:scope:Enabled:name" */
static int fw_xp_state(HKEY k, const char *exe)
{
    char val[1024];
    DWORD n = sizeof val - 1, type;
    if (RegQueryValueExA(k, exe, NULL, &type, (BYTE *)val, &n) != ERROR_SUCCESS || type != REG_SZ)
        return PLAT_FW_ASK;
    val[n] = 0;
    return strstr(val, ":Enabled:") ? PLAT_FW_FINE : PLAT_FW_BLOCKED;
}

int plat_firewall_state(const char *gui, const char *engine)
{
    HKEY k;
    int a, b, xp = fw_is_xp();
    if (!fw_on("StandardProfile") && !fw_on("PublicProfile"))
        return PLAT_FW_FINE;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                      xp ? FW_POLICY "\\StandardProfile\\AuthorizedApplications\\List" : FW_POLICY "\\FirewallRules", 0,
                      KEY_READ, &k) != ERROR_SUCCESS)
        return PLAT_FW_FINE;            /* can't tell: say nothing */
    a = xp ? fw_xp_state(k, engine) : fw_state_of(k, engine, 17);
    b = xp ? fw_xp_state(k, gui) : fw_state_of(k, gui, 6);
    RegCloseKey(k);
    return a > b ? a : b;
}

/* Windows' own netsh, by its full path; its exit code, -1 = didn't run */
static int fw_netsh(const char *args)
{
    char sys[MAX_PATH], exe[MAX_PATH + 16], cmd[2048];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD code = 1;
    UINT n = GetSystemDirectoryA(sys, sizeof sys);
    int k;
    if (!n || n >= sizeof sys)
        return -1;
    snprintf(exe, sizeof exe, "%s\\netsh.exe", sys);
    k = snprintf(cmd, sizeof cmd, "\"%s\" %s", exe, args);
    if (k < 0 || (size_t)k >= sizeof cmd)
        return -1;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    if (!CreateProcessA(exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
        return -1;
    if (WaitForSingleObject(pi.hProcess, 30000) == WAIT_OBJECT_0)
        GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}

int plat_firewall_apply(const char *gui, const char *engine)
{
    const char *exe[2];
    char args[1200];
    int i, bad = 0;
    exe[0] = gui;
    exe[1] = engine;
    for (i = 0; i < 2; i++) {
        if (strchr(exe[i], '"') || strlen(exe[i]) > 1000)
            return -1;
        if (fw_is_xp()) {
            snprintf(args, sizeof args, "firewall set allowedprogram program=\"%s\" name=\"DreamDial\" mode=ENABLE "
                                        "scope=ALL profile=ALL", exe[i]);
        } else {
            /* old rules first: a block left by "Cancel" would win over ours */
            snprintf(args, sizeof args, "advfirewall firewall delete rule name=all dir=in program=\"%s\"", exe[i]);
            fw_netsh(args);     /* (fails when there are none) */
            snprintf(args, sizeof args, "advfirewall firewall add rule name=\"DreamDial\" dir=in action=allow "
                                        "program=\"%s\" enable=yes profile=any", exe[i]);
        }
        bad |= fw_netsh(args) != 0;
    }
    return bad ? -1 : 0;
}

int plat_firewall_allow(void)
{
    char self[PATHB];
    SHELLEXECUTEINFOA se;
    DWORD code = 1;
    if (exe_path(self, sizeof self) != 0)
        return -1;
    memset(&se, 0, sizeof se);
    se.cbSize = sizeof se;
    se.fMask = SEE_MASK_NOCLOSEPROCESS;
    se.lpVerb = fw_is_xp() ? "open" : "runas";  /* XP: the user is an admin already, or it can't be done */
    se.lpFile = self;
    se.lpParameters = "--allow-firewall";
    se.nShow = SW_HIDE;
    if (!ShellExecuteExA(&se) || !se.hProcess)
        return -1;
    if (WaitForSingleObject(se.hProcess, 120000) == WAIT_OBJECT_0)
        GetExitCodeProcess(se.hProcess, &code);
    CloseHandle(se.hProcess);
    return code == 0 ? 0 : -1;
}

/* ------------------------------------------------------------ our files */

static int g_data_skipped;

int plat_data_skipped(void) { return g_data_skipped; }

int plat_user_dir(char *out, size_t cap)
{
    char exe[PATHB], probe[PATHB + 40], base[PATHB];
    DWORD at;
    int n;
    if (plat_exe_dir(exe, sizeof exe) == 0) {
        n = snprintf(out, cap, "%s\\data", exe);
        if (n > 0 && (size_t)n < cap && (at = GetFileAttributesA(out)) != INVALID_FILE_ATTRIBUTES &&
            (at & FILE_ATTRIBUTE_DIRECTORY)) {
            HANDLE h;       /* a CD or Program Files: can't keep anything there */
            snprintf(probe, sizeof probe, "%s\\data\\write-test-%lu.tmp", exe, (unsigned long)GetCurrentProcessId());
            h = CreateFileA(probe, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                            NULL);
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
                return 0;
            }
            g_data_skipped = 1;
        }
    }
    if (env_path(L"LOCALAPPDATA", base, sizeof base) != 0 && env_path(L"APPDATA", base, sizeof base) != 0)
        return -1;
    n = snprintf(out, cap, "%s\\DreamDial", base);
    return n < 0 || (size_t)n >= cap ? -1 : 0;
}

void plat_udp_burst(plat_sock s)
{
    int n = 1024 * 1024;
    setsockopt((SOCKET)s, SOL_SOCKET, SO_SNDBUF, (const char *)&n, sizeof n);
    setsockopt((SOCKET)s, SOL_SOCKET, SO_RCVBUF, (const char *)&n, sizeof n);
}
