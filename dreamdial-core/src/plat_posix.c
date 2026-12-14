/* plat_posix.c - plat.h for Linux (and other POSIX systems). */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "plat.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/random.h>
#endif

int plat_init(void)
{
    return 0;
}

uint64_t plat_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

uint32_t plat_random32(void)
{
    uint32_t v = 0;
#ifdef __linux__
    if (getrandom(&v, sizeof v, 0) == (ssize_t)sizeof v)
        return v;
#endif
    v = (uint32_t)plat_now_ms() * 2654435761u ^ (uint32_t)getpid();
    return v;
}

static int set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)
        return -1;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    return 0;
}

static void mkaddr(struct sockaddr_in *sa, uint32_t ip, uint16_t port)
{
    memset(sa, 0, sizeof *sa);
    sa->sin_family = AF_INET;
    sa->sin_addr.s_addr = htonl(ip);
    sa->sin_port = htons(port);
}

plat_sock plat_tcp_connect(uint32_t ip, uint16_t port)
{
    struct sockaddr_in sa;
    int one = 1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return PLAT_BADSOCK;
    if (set_nonblock(fd) < 0) {
        close(fd);
        return PLAT_BADSOCK;
    }
    /* small game packets over a modem: don't add Nagle delay on our side too */
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    mkaddr(&sa, ip, port);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0 && errno != EINPROGRESS) {
        close(fd);
        return PLAT_BADSOCK;
    }
    return fd;
}

int plat_connect_error(plat_sock s)
{
    int err = 0;
    socklen_t len = sizeof err;
    if (getsockopt((int)s, SOL_SOCKET, SO_ERROR, &err, &len) < 0)
        return errno ? errno : -1;
    return err;
}

plat_sock plat_tcp_listen(uint16_t port)
{
    struct sockaddr_in sa;
    int one = 1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return PLAT_BADSOCK;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    mkaddr(&sa, 0, port);
    if (set_nonblock(fd) < 0 || bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0 ||
        listen(fd, 8) < 0) {
        close(fd);
        return PLAT_BADSOCK;
    }
    return fd;
}

plat_sock plat_tcp_accept(plat_sock ls, uint32_t *ip, uint16_t *port)
{
    struct sockaddr_in sa;
    socklen_t len = sizeof sa;
    int one = 1;
    int fd = accept((int)ls, (struct sockaddr *)&sa, &len);
    if (fd < 0)
        return PLAT_BADSOCK;
    if (set_nonblock(fd) < 0) {
        close(fd);
        return PLAT_BADSOCK;
    }
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (ip)
        *ip = ntohl(sa.sin_addr.s_addr);
    if (port)
        *port = ntohs(sa.sin_port);
    return fd;
}

uint32_t plat_local_ip_towards(uint32_t ip)
{
    struct sockaddr_in sa;
    socklen_t len = sizeof sa;
    uint32_t me = 0;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0)
        return 0;
    mkaddr(&sa, ip, 9);
    if (connect(s, (struct sockaddr *)&sa, sizeof sa) == 0 && getsockname(s, (struct sockaddr *)&sa, &len) == 0)
        me = ntohl(sa.sin_addr.s_addr);
    close(s);
    return me;
}

uint32_t plat_sock_local_ip(plat_sock s)
{
    struct sockaddr_in sa;
    socklen_t len = sizeof sa;
    if (getsockname((int)s, (struct sockaddr *)&sa, &len) < 0 || sa.sin_family != AF_INET)
        return 0;
    return ntohl(sa.sin_addr.s_addr);
}

plat_sock plat_udp_open(uint16_t port, uint16_t *bound)
{
    struct sockaddr_in sa;
    socklen_t len = sizeof sa;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return PLAT_BADSOCK;
    if (set_nonblock(fd) < 0) {
        close(fd);
        return PLAT_BADSOCK;
    }
    mkaddr(&sa, 0, port);
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
        close(fd);
        return PLAT_BADSOCK;
    }
    if (bound) {
        if (getsockname(fd, (struct sockaddr *)&sa, &len) == 0)
            *bound = ntohs(sa.sin_port);
        else
            *bound = port;
    }
    return fd;
}

plat_sock plat_icmp_open(void)
{
#ifdef __linux__
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
    if (fd < 0)
        return PLAT_BADSOCK;
    if (set_nonblock(fd) < 0) {
        close(fd);
        return PLAT_BADSOCK;
    }
    return fd;
#else
    return PLAT_BADSOCK;
#endif
}

static long ret(ssize_t r)
{
    if (r >= 0)
        return (long)r;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
        return PLAT_AGAIN;
    return PLAT_ERR;
}

long plat_send(plat_sock s, const void *p, size_t n)
{
#ifdef MSG_NOSIGNAL
    return ret(send((int)s, p, n, MSG_NOSIGNAL));
#else
    return ret(send((int)s, p, n, 0));
#endif
}

long plat_recv(plat_sock s, void *p, size_t n)
{
    return ret(recv((int)s, p, n, 0));
}

long plat_sendto(plat_sock s, const void *p, size_t n, uint32_t ip, uint16_t port)
{
    struct sockaddr_in sa;
    mkaddr(&sa, ip, port);
    return ret(sendto((int)s, p, n, 0, (struct sockaddr *)&sa, sizeof sa));
}

long plat_recvfrom(plat_sock s, void *p, size_t n, uint32_t *ip, uint16_t *port)
{
    struct sockaddr_in sa;
    socklen_t len = sizeof sa;
    ssize_t r;
    memset(&sa, 0, sizeof sa);
    r = recvfrom((int)s, p, n, 0, (struct sockaddr *)&sa, &len);
    if (r >= 0) {
        *ip = ntohl(sa.sin_addr.s_addr);
        *port = ntohs(sa.sin_port);
    }
    return ret(r);
}

void plat_shutdown_wr(plat_sock s)
{
    shutdown((int)s, SHUT_WR);
}

void plat_close(plat_sock s)
{
    if (s != PLAT_BADSOCK)
        close((int)s);
}

struct plat_serial {
    int fd;
    int is_sock;                    /* plat_serial_from_sock */
    int (*carrier)(void *ctx);
    void *ctx;
};

int plat_sockpair(plat_sock out[2])
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
        return -1;
    if (set_nonblock(sv[0]) < 0 || set_nonblock(sv[1]) < 0) {
        close(sv[0]);
        close(sv[1]);
        return -1;
    }
#ifdef SO_NOSIGPIPE
    {
        int one = 1;
        setsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
        setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    }
#endif
    out[0] = sv[0];
    out[1] = sv[1];
    return 0;
}

plat_serial *plat_serial_from_sock(plat_sock s, int (*carrier)(void *ctx), void *ctx)
{
    plat_serial *ser = calloc(1, sizeof *ser);
    if (!ser)
        return NULL;
    ser->fd = (int)s;
    ser->is_sock = 1;
    ser->carrier = carrier;
    ser->ctx = ctx;
    return ser;
}

static speed_t baud_const(unsigned baud)
{
    switch (baud) {
    case 9600: return B9600;
    case 19200: return B19200;
    case 38400: return B38400;
    case 115200: return B115200;
    default: return B57600;
    }
}

plat_serial *plat_serial_open(const char *path, unsigned baud, char *err, size_t errlen)
{
    struct termios t;
    plat_serial *s;
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        snprintf(err, errlen, "%s", strerror(errno));
        return NULL;
    }
#ifdef TIOCEXCL
    ioctl(fd, TIOCEXCL);   /* keep other programs off it */
#endif
    if (tcgetattr(fd, &t) < 0) {
        snprintf(err, errlen, "not a serial port (%s)", strerror(errno));
        close(fd);
        return NULL;
    }
    cfmakeraw(&t);
    t.c_cflag |= CLOCAL | CREAD | HUPCL;
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    cfsetispeed(&t, baud_const(baud));
    cfsetospeed(&t, baud_const(baud));
    if (tcsetattr(fd, TCSANOW, &t) < 0) {
        snprintf(err, errlen, "can't set up the port (%s)", strerror(errno));
        close(fd);
        return NULL;
    }
    tcflush(fd, TCIOFLUSH);
    s = calloc(1, sizeof *s);
    if (!s) {
        snprintf(err, errlen, "out of memory");
        close(fd);
        return NULL;
    }
    s->fd = fd;
    return s;
}

long plat_serial_read(plat_serial *s, void *p, size_t n)
{
    if (s->is_sock) {
        ssize_t r = recv(s->fd, p, n, 0);
        return r == 0 ? PLAT_ERR : ret(r);       /* the softmodem side went away */
    }
    return ret(read(s->fd, p, n));
}

long plat_serial_write(plat_serial *s, const void *p, size_t n)
{
    if (s->is_sock)
        return plat_send(s->fd, p, n);
    return ret(write(s->fd, p, n));
}

int plat_serial_carrier(plat_serial *s)
{
    int bits = 0;
    if (s->is_sock)
        return s->carrier ? s->carrier(s->ctx) : -1;
    if (ioctl(s->fd, TIOCMGET, &bits) < 0)
        return -1;
    return (bits & TIOCM_CAR) ? 1 : 0;
}

void plat_serial_flush_input(plat_serial *s)
{
    if (s->is_sock) {
        char junk[512];
        while (recv(s->fd, junk, sizeof junk, 0) > 0)
            ;
        return;
    }
    tcflush(s->fd, TCIFLUSH);
}

void plat_serial_close(plat_serial *s)
{
    if (!s)
        return;
#ifdef TIOCNXCL
    if (!s->is_sock)
        ioctl(s->fd, TIOCNXCL);
#endif
    close(s->fd);
    free(s);
}

int plat_poll_serial(plat_pollent *e, size_t n, plat_serial *ser, int ser_want,
                     int *ser_got, int timeout_ms)
{
    struct pollfd pf[1025];
    size_t i, k;
    int r;
    if (n > 1024)
        n = 1024;
    for (i = 0; i < n; i++) {
        pf[i].fd = (int)e[i].s;
        pf[i].events = (short)(((e[i].want & PLAT_READ) ? POLLIN : 0) | ((e[i].want & PLAT_WRITE) ? POLLOUT : 0));
        pf[i].revents = 0;
        e[i].got = 0;
    }
    k = n;
    if (ser) {
        pf[k].fd = ser->fd;
        pf[k].events = (short)(((ser_want & PLAT_READ) ? POLLIN : 0) | ((ser_want & PLAT_WRITE) ? POLLOUT : 0));
        pf[k].revents = 0;
        k++;
    }
    if (ser_got)
        *ser_got = 0;
    r = poll(pf, (nfds_t)k, timeout_ms);
    if (r <= 0)
        return r < 0 && errno == EINTR ? 0 : r;
    for (i = 0; i < n; i++) {
        if (pf[i].revents & (POLLIN | POLLERR | POLLHUP))
            e[i].got |= PLAT_READ;
        if (pf[i].revents & (POLLOUT | POLLERR | POLLHUP))
            e[i].got |= PLAT_WRITE;
    }
    if (ser && ser_got) {
        if (pf[n].revents & (POLLIN | POLLERR | POLLHUP))
            *ser_got |= PLAT_READ;
        if (pf[n].revents & (POLLOUT | POLLERR | POLLHUP))
            *ser_got |= PLAT_WRITE;
    }
    return r;
}

int plat_poll(plat_pollent *e, size_t n, int timeout_ms)
{
    return plat_poll_serial(e, n, NULL, 0, NULL, timeout_ms);
}

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void *stdin_reader(void *arg)
{
    char line[256];
    (void)arg;
    while (fgets(line, sizeof line, stdin)) {
        if (strncmp(line, "stop", 4) == 0)
            break;
    }
    g_stop = 1;
    return NULL;
}

void plat_stop_watch(int watch_stdin)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    if (watch_stdin) {
        pthread_t th;
        if (pthread_create(&th, NULL, stdin_reader, NULL) == 0)
            pthread_detach(th);
    }
}

int plat_stop_requested(void)
{
    return g_stop != 0;
}

void plat_request_stop(void)
{
    g_stop = 1;
}

void plat_stop_clear(void)
{
    g_stop = 0;
}

struct plat_thread {
    pthread_t th;
    void (*fn)(void *ctx);
    void *ctx;
};

static void *thread_main(void *a)
{
    plat_thread *t = a;
    t->fn(t->ctx);
    return NULL;
}

plat_thread *plat_thread_start(void (*fn)(void *ctx), void *ctx)
{
    plat_thread *t = calloc(1, sizeof *t);
    if (!t)
        return NULL;
    t->fn = fn;
    t->ctx = ctx;
    if (pthread_create(&t->th, NULL, thread_main, t) != 0) {
        free(t);
        return NULL;
    }
    return t;
}

void plat_thread_join(plat_thread *t)
{
    if (!t)
        return;
    pthread_join(t->th, NULL);
    free(t);
}

int plat_thread_realtime(void)
{
    /* SCHED_FIFO needs CAP_SYS_NICE or an rtprio limit; without it the
     * normal scheduler is used (what the Python path has today). */
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = 10;
    return pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0;
}

void plat_sleep_ms(unsigned ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
        ;
}

/* ---- files ---- */

int plat_mkdir(const char *path)
{
    struct stat st;
    if (mkdir(path, 0755) == 0)
        return 0;
    return (errno == EEXIST && stat(path, &st) == 0 && S_ISDIR(st.st_mode)) ? 0 : -1;
}

int plat_list_dir(const char *dir, void (*fn)(void *ctx, const char *name), void *ctx)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    if (!d)
        return -1;
    while ((e = readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
            fn(ctx, e->d_name);
    closedir(d);
    return 0;
}

int plat_replace_file(const char *from, const char *to)
{
    return rename(from, to) == 0 ? 0 : -1;
}

int64_t plat_file_mtime(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (int64_t)st.st_mtime : -1;
}

/* ---- for the HTTPS client ---- */

size_t plat_system_dns(uint32_t *out, size_t max)
{
    FILE *f = fopen("/etc/resolv.conf", "r");
    char line[256];
    size_t n = 0;
    if (!f)
        return 0;
    while (n < max && fgets(line, sizeof line, f)) {
        char addr[64];
        struct in_addr a;
        if (sscanf(line, " nameserver %63s", addr) == 1 && inet_pton(AF_INET, addr, &a) == 1)
            out[n++] = ntohl(a.s_addr);
    }
    fclose(f);
    return n;
}

/* Whole file + a NUL, at most 4 MB (bundles are ~200 KB). NULL if unreadable. */
static uint8_t *read_small_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *buf = NULL, *nb;
    size_t n = 0, cap = 0, k;
    if (!f)
        return NULL;
    for (;;) {
        if (cap - n < 4096) {
            if (cap >= 4u << 20 || !(nb = realloc(buf, cap ? cap * 2 : 65536)))
                goto bad;
            buf = nb;
            cap = cap ? cap * 2 : 65536;
        }
        k = fread(buf + n, 1, cap - n - 1, f);
        n += k;
        if (k == 0)
            break;
    }
    if (ferror(f))
        goto bad;
    fclose(f);
    buf[n] = 0;
    *len = n + 1;
    return buf;
bad:
    fclose(f);
    free(buf);
    return NULL;
}

int plat_ca_certs(void (*fn)(void *ctx, const uint8_t *data, size_t n), void *ctx)
{
    static const char *const paths[] = {
        "/etc/ssl/certs/ca-certificates.crt",                   /* Debian, Ubuntu, Arch, Gentoo */
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",    /* Fedora, RHEL */
        "/etc/pki/tls/certs/ca-bundle.crt",                     /* older Fedora / RHEL */
        "/etc/ssl/ca-bundle.pem",                               /* openSUSE */
        "/etc/ssl/cert.pem",                                    /* Alpine, Void, macOS-likes */
    };
    const char *env = getenv("SSL_CERT_FILE");
    size_t i, len;
    uint8_t *b;
    if (env && *env && (b = read_small_file(env, &len))) {
        fn(ctx, b, len);
        free(b);
        return 1;
    }
    for (i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        if ((b = read_small_file(paths[i], &len))) {
            fn(ctx, b, len);
            free(b);
            return 1;
        }
    }
    return 0;
}

/* `ip link` order (ifindex), Ethernet-type interfaces only (link/ether),
 * as Python's uuid._ip_getnode reads them. */
int plat_mac(uint8_t out[6])
{
    DIR *d = opendir("/sys/class/net");
    struct dirent *de;
    long best_idx[2] = { -1, -1 };     /* [0] universal, [1] local */
    uint8_t best[2][6];
    int k;
    if (!d)
        return -1;
    while ((de = readdir(d))) {
        char path[300], line[64];
        unsigned m[6];
        long idx, type;
        FILE *f;
        int local, i, ok;
        if (de->d_name[0] == '.' || strlen(de->d_name) > 64)
            continue;
        snprintf(path, sizeof path, "/sys/class/net/%s/type", de->d_name);
        if (!(f = fopen(path, "r")))
            continue;
        ok = fgets(line, sizeof line, f) != NULL;
        fclose(f);
        if (!ok || (type = strtol(line, NULL, 10)) != 1)     /* ARPHRD_ETHER */
            continue;
        snprintf(path, sizeof path, "/sys/class/net/%s/ifindex", de->d_name);
        if (!(f = fopen(path, "r")))
            continue;
        ok = fgets(line, sizeof line, f) != NULL;
        fclose(f);
        if (!ok || (idx = strtol(line, NULL, 10)) < 0)
            continue;
        snprintf(path, sizeof path, "/sys/class/net/%s/address", de->d_name);
        if (!(f = fopen(path, "r")))
            continue;
        ok = fgets(line, sizeof line, f) != NULL;
        fclose(f);
        if (!ok || sscanf(line, "%2x:%2x:%2x:%2x:%2x:%2x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6)
            continue;
        if (!(m[0] | m[1] | m[2] | m[3] | m[4] | m[5]))
            continue;
        local = (m[0] & 2) != 0;
        if (best_idx[local] >= 0 && best_idx[local] <= idx)
            continue;
        best_idx[local] = idx;
        for (i = 0; i < 6; i++)
            best[local][i] = (uint8_t)m[i];
    }
    closedir(d);
    k = best_idx[0] >= 0 ? 0 : best_idx[1] >= 0 ? 1 : -1;
    if (k < 0)
        return -1;
    memcpy(out, best[k], 6);
    return 0;
}
