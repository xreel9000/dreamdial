/* plat_win32.c - plat.h for Windows. Built against the XP API
 * (_WIN32_WINNT 0x0501) so the same code can serve XP later; tested on
 * Windows 7+ first.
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
    /* timeGetTime wraps every 49.7 days; count the wraps */
    static DWORD last;
    static uint64_t high;
    DWORD now = timeGetTime();
    if (now < last)
        high += (uint64_t)1 << 32;
    last = now;
    return high | now;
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
    h = CreateFileA(full, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        win_error(err, errlen, GetLastError());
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
        win_error(err, errlen, GetLastError());
        CloseHandle(h);
        return NULL;
    }
    /* reads return at once with what is there; writes give up after 20 ms
     * and report what went out */
    memset(&to, 0, sizeof to);
    to.ReadIntervalTimeout = MAXDWORD;
    to.ReadTotalTimeoutMultiplier = 0;
    to.ReadTotalTimeoutConstant = 0;
    to.WriteTotalTimeoutMultiplier = 0;
    to.WriteTotalTimeoutConstant = 20;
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
    return s;
}

static void queues(plat_serial *s, DWORD *in, DWORD *out)
{
    COMSTAT st;
    DWORD errs = 0;
    memset(&st, 0, sizeof st);
    if (!ClearCommError(s->h, &errs, &st)) {
        *in = *out = 0;
        return;
    }
    *in = st.cbInQue;
    *out = st.cbOutQue;
}

long plat_serial_read(plat_serial *s, void *p, size_t n)
{
    DWORD got = 0;
    if (s->sock != INVALID_SOCKET) {
        long r = plat_recv((plat_sock)s->sock, p, n);
        return r == 0 ? PLAT_ERR : r;       /* the softmodem side went away */
    }
    if (n > 65536)
        n = 65536;
    if (!ReadFile(s->h, p, (DWORD)n, &got, NULL))
        return PLAT_ERR;
    return got ? (long)got : PLAT_AGAIN;
}

long plat_serial_write(plat_serial *s, const void *p, size_t n)
{
    DWORD in, out, room, put = 0;
    if (s->sock != INVALID_SOCKET)
        return plat_send((plat_sock)s->sock, p, n);
    queues(s, &in, &out);
    room = out < SERIAL_QUEUE ? SERIAL_QUEUE - out : 0;
    if (room == 0)
        return PLAT_AGAIN;
    if (n > room)
        n = room;
    if (!WriteFile(s->h, p, (DWORD)n, &put, NULL)) {
        if (GetLastError() == ERROR_TIMEOUT || GetLastError() == ERROR_COUNTER_TIMEOUT)
            return put ? (long)put : PLAT_AGAIN;
        return PLAT_ERR;
    }
    return put ? (long)put : PLAT_AGAIN;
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
    if (s->sock != INVALID_SOCKET)
        closesocket(s->sock);
    else
        CloseHandle(s->h);
    free(s);
}

/* ------------------------------------------------------------ waiting */

static int serial_ready(plat_serial *ser, int want)
{
    DWORD in, out;
    int got = 0;
    queues(ser, &in, &out);
    if ((want & PLAT_READ) && in)
        got |= PLAT_READ;
    if ((want & PLAT_WRITE) && out < SERIAL_QUEUE)
        got |= PLAT_WRITE;
    return got;
}

/* select() on the sockets; returns ready count, fills e[].got */
static int select_socks(plat_pollent *e, size_t n, int timeout_ms)
{
    static fd_set rd, wr, ex;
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

static DWORD WINAPI stdin_reader(LPVOID arg)
{
    char line[256];
    (void)arg;
    while (fgets(line, sizeof line, stdin)) {
        if (strncmp(line, "stop", 4) == 0)
            break;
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

int plat_mkdir(const char *path)
{
    DWORD a;
    if (CreateDirectoryA(path, NULL))
        return 0;
    a = GetFileAttributesA(path);
    return (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) ? 0 : -1;
}

int plat_list_dir(const char *dir, void (*fn)(void *ctx, const char *name), void *ctx)
{
    char pat[MAX_PATH + 4];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    if (snprintf(pat, sizeof pat, "%s\\*", dir) >= (int)sizeof pat)
        return -1;
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND ? 0 : -1;
    do {
        if (strcmp(fd.cFileName, ".") && strcmp(fd.cFileName, ".."))
            fn(ctx, fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return 0;
}

int plat_replace_file(const char *from, const char *to)
{
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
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

/* Windows fills the ROOT store lazily (Automatic Root Certificates Update):
 * a root nobody on this PC has needed yet may be missing until Windows
 * itself fetches it. */
int plat_ca_certs(void (*fn)(void *ctx, const uint8_t *data, size_t n), void *ctx)
{
    HCERTSTORE st = CertOpenSystemStoreA(0, "ROOT");
    PCCERT_CONTEXT c = NULL;
    int n = 0;
    if (!st)
        return 0;
    while ((c = CertEnumCertificatesInStore(st, c)) != NULL) {
        if (c->dwCertEncodingType & X509_ASN_ENCODING) {
            fn(ctx, c->pbCertEncoded, c->cbCertEncoded);
            n++;
        }
    }
    CertCloseStore(st, 0);
    return n;
}

/* Python's uuid.getnode() on Windows takes the node of UuidCreateSequential
 * (a network adapter's MAC); do the same. */
int plat_mac(uint8_t out[6])
{
    UUID u;
    if (UuidCreateSequential(&u) != RPC_S_OK)     /* RPC_S_UUID_LOCAL_ONLY = no adapter */
        return -1;
    memcpy(out, u.Data4 + 2, 6);
    return (out[0] | out[1] | out[2] | out[3] | out[4] | out[5]) ? 0 : -1;
}
