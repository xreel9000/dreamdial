/* SPDX-License-Identifier: MPL-2.0 */
/* plat_posix.c - plat.h for Linux (and other POSIX systems). */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "plat.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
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

int plat_lans(plat_lan *out, int max)
{
    struct ifaddrs *list, *a;
    int n = 0;
    if (getifaddrs(&list) != 0)
        return 0;
    for (a = list; a && n < max; a = a->ifa_next) {
        struct sockaddr_in ip, mask;
        if (!a->ifa_addr || !a->ifa_netmask || a->ifa_addr->sa_family != AF_INET || !(a->ifa_flags & IFF_RUNNING) ||
            !(a->ifa_flags & IFF_UP) || (a->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)))
            continue;
        memcpy(&ip, a->ifa_addr, sizeof ip);
        memcpy(&mask, a->ifa_netmask, sizeof mask);
        out[n].ip = ntohl(ip.sin_addr.s_addr);
        out[n++].mask = ntohl(mask.sin_addr.s_addr);
    }
    freeifaddrs(list);
    return n;
}

int plat_arp_mac(uint32_t ip, uint8_t mac[6])
{
    /* "IP address  HW type  Flags  HW address  Mask  Device" (Linux) */
    FILE *f = fopen("/proc/net/arp", "r");
    char line[256];
    int ok = -1;
    if (!f)
        return -1;
    while (ok != 0 && fgets(line, sizeof line, f)) {
        unsigned a[4], m[6], type, flags;
        int k;
        if (sscanf(line, "%3u.%3u.%3u.%3u 0x%x 0x%x %2x:%2x:%2x:%2x:%2x:%2x", &a[0], &a[1], &a[2], &a[3], &type,
                   &flags, &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 12 ||
            !(flags & 2) || (a[0] << 24 | a[1] << 16 | a[2] << 8 | a[3]) != ip)
            continue;
        for (k = 0; k < 6; k++)
            mac[k] = (uint8_t)m[k];
        ok = 0;
    }
    fclose(f);
    return ok;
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

static int g_open_why;

int plat_serial_open_why(void)
{
    return g_open_why;
}

plat_serial *plat_serial_open(const char *path, unsigned baud, char *err, size_t errlen)
{
    struct termios t;
    plat_serial *s;
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    g_open_why = PLAT_OPEN_OTHER;
    if (fd < 0) {
        int e = errno;
        g_open_why = e == EBUSY ? PLAT_OPEN_BUSY                    /* another program has it (TIOCEXCL) */
                   : e == EACCES || e == EPERM ? PLAT_OPEN_DENIED
                   : e == ENOENT || e == ENODEV || e == ENXIO ? PLAT_OPEN_GONE
                   : PLAT_OPEN_OTHER;
        snprintf(err, errlen, "%s", strerror(e));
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
    {
        struct termios t;
        long r = ret(read(s->fd, p, n));
        return r == 0 && n && tcgetattr(s->fd, &t) != 0 ? PLAT_ERR : r;     /* 0 and no terminal: unplugged */
    }
}

long plat_serial_write(plat_serial *s, const void *p, size_t n)
{
    if (s->is_sock)
        return plat_send(s->fd, p, n);
    return ret(write(s->fd, p, n));
}

long plat_serial_write_wait(plat_serial *s, const void *p, size_t n)
{
    return plat_serial_write(s, p, n);      /* Linux drivers keep up */
}

static int read_line(const char *dir, const char *name, char *out, size_t cap)
{
    char p[512];
    FILE *f;
    size_t n;
    snprintf(p, sizeof p, "%s/%s", dir, name);
    out[0] = 0;
    if (!(f = fopen(p, "r")))
        return -1;
    if (!fgets(out, (int)cap, f))
        out[0] = 0;
    fclose(f);
    n = strlen(out);
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' '))
        out[--n] = 0;
    return out[0] ? 0 : -1;
}

/* The vendor and device names from pci.ids (hwdata), "" when not there
 * (want_vendor: "<vendor> PCI modem" when only the vendor is). */
static void pci_name(unsigned vid, unsigned did, char *out, size_t cap, int want_vendor)
{
    static const char *const files[] = {"/usr/share/hwdata/pci.ids", "/usr/share/misc/pci.ids",
                                        "/usr/share/pci.ids"};
    char line[256], ven[96] = "", key[8];
    FILE *f = NULL;
    size_t i;
    out[0] = 0;
    for (i = 0; !f && i < sizeof files / sizeof files[0]; i++)
        f = fopen(files[i], "r");
    if (!f)
        return;
    snprintf(key, sizeof key, "%04x", vid);
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!ven[0]) {
            if (!strncmp(line, key, 4) && line[4] == ' ')
                snprintf(ven, sizeof ven, "%.90s", line + 6);
            continue;
        }
        if (line[0] != '\t' && line[0] != '#')
            break;                          /* the next vendor: device not listed */
        if (line[0] == '\t' && line[1] != '\t' && strtoul(line + 1, NULL, 16) == did && line[5] == ' ') {
            snprintf(out, cap, "%.40s %.50s", ven, line + 7);
            break;
        }
    }
    fclose(f);
    if (!out[0] && ven[0] && want_vendor)
        snprintf(out, cap, "%.60s PCI modem", ven);
}

static int contains_ci(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    for (; *hay; hay++)
        if (!strncasecmp(hay, needle, n))
            return 1;
    return 0;
}

/* /sys/bus/pci/devices: class 07 03 = modem (a winmodem or a hardware one),
 * and 07 00 = serial controller when its name says modem (hardware modems
 * that show up as a 16550 UART, e.g. a USR 5610). The tty is a child. */
static int pci_modems(plat_usb_modem *out, int max)
{
    const char *root = "/sys/bus/pci/devices";
    DIR *d = max > 0 ? opendir(root) : NULL;
    struct dirent *e;
    int n = 0;
    if (!d)
        return 0;
    while (n < max && (e = readdir(d)) != NULL) {
        char dev[300], tdir[80], buf[64], devreal[PATH_MAX], treal[PATH_MAX];
        unsigned long cls;
        plat_usb_modem m;
        DIR *td;
        struct dirent *t;
        if (e->d_name[0] == '.')
            continue;
        snprintf(dev, sizeof dev, "%s/%s", root, e->d_name);
        if (read_line(dev, "class", buf, sizeof buf))
            continue;
        cls = strtoul(buf, NULL, 16) >> 8;
        if (cls != 0x0703 && cls != 0x0700)
            continue;
        memset(&m, 0, sizeof m);
        if (!read_line(dev, "vendor", buf, sizeof buf))
            m.vid = (unsigned)strtoul(buf, NULL, 16);
        if (!read_line(dev, "device", buf, sizeof buf))
            m.pid = (unsigned)strtoul(buf, NULL, 16);
        pci_name(m.vid, m.pid, m.name, sizeof m.name, cls == 0x0703);
        if (cls == 0x0700 && !contains_ci(m.name, "modem"))
            continue;                       /* a plain serial card */
        if (!m.name[0])
            snprintf(m.name, sizeof m.name, "PCI modem");
        /* its tty sits somewhere below it (newer kernels add serial-base
         * levels in between): match by path */
        if (realpath(dev, devreal) && (td = opendir("/sys/class/tty")) != NULL) {
            size_t dl = strlen(devreal);
            while (!m.port[0] && (t = readdir(td)) != NULL) {
                snprintf(tdir, sizeof tdir, "/sys/class/tty/%.40s", t->d_name);
                if (t->d_name[0] != '.' && realpath(tdir, treal) && !strncmp(treal, devreal, dl) && treal[dl] == '/')
                    snprintf(m.port, sizeof m.port, "/dev/%.40s", t->d_name);
            }
            closedir(td);
        }
        snprintf(m.bus, sizeof m.bus, "PCI");
        snprintf(tdir, sizeof tdir, "%.70s/driver", dev);    /* bound to a kernel driver */
        m.has_driver = m.port[0] || access(tdir, F_OK) == 0;
        out[n++] = m;
    }
    closedir(d);
    return n;
}

int plat_same_port(const char *a, const char *b)
{
    if (!strncmp(a, "\\\\.\\", 4))
        a += 4;
    if (!strncmp(b, "\\\\.\\", 4))
        b += 4;
    return !strcmp(a, b);
}

/* /sys/bus/usb/devices: devices with a communications interface (CDC ACM
 * modems) or a tty, plus the Apple USB Modem (vendor-specific, a softmodem) */
int plat_usb_modems(plat_usb_modem *out, int max)
{
    const char *root = "/sys/bus/usb/devices";
    DIR *d = opendir(root), *di;
    struct dirent *e, *f;
    int n = 0;
    if (!d)
        return 0;
    while (n < max && (e = readdir(d)) != NULL) {
        char dev[300], buf[128], prod[96] = "", mfr[64] = "";
        unsigned vid, pid;
        int comm = 0;
        plat_usb_modem m;
        if (e->d_name[0] == '.' || strchr(e->d_name, ':'))
            continue;
        snprintf(dev, sizeof dev, "%s/%s", root, e->d_name);
        if (read_line(dev, "idVendor", buf, sizeof buf) || sscanf(buf, "%x", &vid) != 1 ||
            read_line(dev, "idProduct", buf, sizeof buf) || sscanf(buf, "%x", &pid) != 1)
            continue;
        memset(&m, 0, sizeof m);
        /* its interfaces: <dev>:<config>.<n> */
        if ((di = opendir(dev)) != NULL) {
            while ((f = readdir(di)) != NULL) {
                char itf[600], tdir[700];
                DIR *td;
                struct dirent *t;
                if (strncmp(f->d_name, e->d_name, strlen(e->d_name)) || f->d_name[strlen(e->d_name)] != ':')
                    continue;
                snprintf(itf, sizeof itf, "%s/%s", dev, f->d_name);
                if (!read_line(itf, "bInterfaceClass", buf, sizeof buf) && !strcmp(buf, "02"))
                    comm = 1;
                snprintf(tdir, sizeof tdir, "%s/tty", itf);
                if ((td = opendir(tdir)) != NULL) {
                    while ((t = readdir(td)) != NULL)
                        if (t->d_name[0] != '.' && !m.port[0])
                            snprintf(m.port, sizeof m.port, "/dev/%.40s", t->d_name);
                    closedir(td);
                }
            }
            closedir(di);
        }
        if (!(comm || (vid == 0x05ac && pid == 0x1401)))
            continue;
        {
            char bus[16], num[16], node[48];
            if (!read_line(dev, "busnum", bus, sizeof bus) && !read_line(dev, "devnum", num, sizeof num)) {
                snprintf(node, sizeof node, "/dev/bus/usb/%03d/%03d", atoi(bus), atoi(num));
                m.denied = access(node, R_OK | W_OK) != 0 && errno == EACCES;
            }
        }
        read_line(dev, "product", prod, sizeof prod);
        read_line(dev, "manufacturer", mfr, sizeof mfr);
        if (prod[0] && mfr[0] && strncmp(prod, mfr, strlen(mfr)))
            snprintf(m.name, sizeof m.name, "%.40s %.50s", mfr, prod);
        else
            snprintf(m.name, sizeof m.name, "%.90s", prod[0] ? prod : "USB modem");
        m.vid = vid;
        m.pid = pid;
        snprintf(m.bus, sizeof m.bus, "USB");
        m.has_driver = m.port[0] || (vid == 0x05ac && pid == 0x1401);
        out[n++] = m;
    }
    closedir(d);
    return n + pci_modems(out + n, max - n);
}

const char *plat_serial_detail(plat_serial *s, char *buf, size_t n)
{
    int q = 0;
#ifdef TIOCOUTQ
    if (ioctl(s->fd, TIOCOUTQ, &q) < 0)
        q = -1;
#endif
    snprintf(buf, n, "send queue %d bytes", q);
    return buf;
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

static volatile sig_atomic_t g_dead_sites;
static volatile sig_atomic_t g_vmu_2d;
static volatile sig_atomic_t g_vmu_blue;
static volatile sig_atomic_t g_line_test;

#ifdef SIGUSR1
static void on_line_test(int sig)
{
    g_line_test = sig == SIGUSR2 ? 2 : 1;
}
#endif

void plat_set_line_test(int kind)
{
    g_line_test = kind;
}

int plat_take_line_test(void)
{
    int k = g_line_test;
    if (k)
        g_line_test = 0;            /* (a second request in between is the same test) */
    return k;
}

/* "dead-sites 1" / "dead-sites 0" on stdin (the GUI's live switch) */
void plat_set_dead_sites(int on)
{
    g_dead_sites = on;
}

int plat_dead_sites(void)
{
    return g_dead_sites != 0;
}

void plat_set_vmu_2d(int on)
{
    g_vmu_2d = on;
}

int plat_vmu_2d(void)
{
    return g_vmu_2d != 0;
}

void plat_set_vmu_blue(int on)
{
    g_vmu_blue = on;
}

int plat_vmu_blue(void)
{
    return g_vmu_blue != 0;
}

/* fgets() on a plain descriptor; a longer line comes in pieces, as there. 0 = end */
static int stdin_line(int fd, char *line, size_t cap)
{
    size_t n = 0;
    while (n + 1 < cap) {
        ssize_t r = read(fd, line + n, 1);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        if (line[n++] == '\n')
            break;
    }
    line[n] = 0;
    return n > 0;
}

static void *stdin_reader(void *arg)
{
    char line[256];
    (void)arg;
    /* never through stdin's FILE: exit() waits for its lock, and a blocked fgets holds it */
    while (stdin_line(0, line, sizeof line)) {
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
#ifdef SIGUSR1
    sa.sa_handler = on_line_test;
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);
#endif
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
    return rmdir(path) == 0 ? 0 : -1;
}

int plat_list_dir(const char *dir, void (*fn)(void *ctx, const char *name), void *ctx)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    int err;
    if (!d)
        return -1;
    while (errno = 0, (e = readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
            fn(ctx, e->d_name);
    err = errno;        /* 0 = the end of the folder, else it broke off part way */
    closedir(d);
    return err ? -1 : 0;
}

int plat_replace_file(const char *from, const char *to)
{
    return rename(from, to) == 0 ? 0 : -1;
}

struct plat_lock {
    int fd;
};

plat_lock *plat_lock_file(const char *path, int *busy)
{
    plat_lock *l = malloc(sizeof *l);
    struct flock k;
    *busy = 0;
    if (!l)
        return NULL;
    if ((l->fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600)) < 0) {
        free(l);
        return NULL;
    }
    memset(&k, 0, sizeof k);
    k.l_type = F_WRLCK;
    k.l_whence = SEEK_SET;
    if (fcntl(l->fd, F_SETLK, &k) != 0) {
        *busy = errno == EACCES || errno == EAGAIN;
        close(l->fd);
        free(l);
        return NULL;
    }
    return l;
}

int plat_lock_note(plat_lock *l, const char *note)
{
    size_t n = strlen(note);
    return ftruncate(l->fd, 0) == 0 && pwrite(l->fd, note, n, 0) == (ssize_t)n ? 0 : -1;
}

void plat_lock_free(plat_lock *l)
{
    if (!l)
        return;
    if (ftruncate(l->fd, 0) != 0) {
        /* an old note only sends the next program to a closed port */
    }
    close(l->fd);
    free(l);
}

int64_t plat_file_mtime(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (int64_t)st.st_mtime : -1;
}

int plat_is_link(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 && S_ISLNK(st.st_mode);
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

/* ------------------------------------------------------------------ */
/* the GUI backend: loopback server, mutex, child programs             */
/* ------------------------------------------------------------------ */

#include <limits.h>
#include <sys/wait.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif

extern char **environ;

plat_sock plat_tcp_listen_local(uint16_t port, uint16_t *bound)
{
    return plat_tcp_listen_on(0x7f000001u, port, bound);
}

plat_sock plat_tcp_listen_on(uint32_t ip, uint16_t port, uint16_t *bound)
{
    struct sockaddr_in sa;
    socklen_t len = sizeof sa;
    int one = 1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return PLAT_BADSOCK;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    mkaddr(&sa, ip, port);
    if (set_nonblock(fd) < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ||
        bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0 || listen(fd, 16) < 0 ||
        getsockname(fd, (struct sockaddr *)&sa, &len) < 0) {
        close(fd);
        return PLAT_BADSOCK;
    }
    if (bound)
        *bound = ntohs(sa.sin_port);
    return fd;
}

struct plat_mutex {
    pthread_mutex_t m;
};

plat_mutex *plat_mutex_new(void)
{
    plat_mutex *m = calloc(1, sizeof *m);
    if (m && pthread_mutex_init(&m->m, NULL) != 0) {
        free(m);
        return NULL;
    }
    return m;
}

void plat_mutex_lock(plat_mutex *m) { pthread_mutex_lock(&m->m); }
void plat_mutex_unlock(plat_mutex *m) { pthread_mutex_unlock(&m->m); }

void plat_mutex_free(plat_mutex *m)
{
    if (!m)
        return;
    pthread_mutex_destroy(&m->m);
    free(m);
}

struct plat_proc {
    pid_t pid;
    int in, out;        /* our ends: its stdin, its stdout; -1 = none */
};

/* name -> a runnable path (name itself when it has a '/'). */
static int find_program(const char *name, char *out, size_t cap)
{
    const char *path, *p;
    if (strchr(name, '/')) {
        if (strlen(name) >= cap || access(name, X_OK) != 0)
            return -1;
        strcpy(out, name);
        return 0;
    }
    path = getenv("PATH");
    if (!path || !*path)
        path = "/usr/local/bin:/usr/bin:/bin";
    for (p = path; *p;) {
        const char *e = strchr(p, ':');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n && n + 1 + strlen(name) < cap) {
            struct stat st;
            memcpy(out, p, n);
            out[n] = '/';
            strcpy(out + n + 1, name);
            if (access(out, X_OK) == 0 && stat(out, &st) == 0 && S_ISREG(st.st_mode))
                return 0;
        }
        p += n;
        if (*p == ':')
            p++;
    }
    return -1;
}

int plat_have_program(const char *name)
{
    char path[PATH_MAX];
    return find_program(name, path, sizeof path) == 0;
}

/* Our environment with extra overriding entries of the same name. */
static char **merged_env(const char *const *extra)
{
    size_t n = 0, k = 0, i, j;
    char **env;
    while (environ && environ[n])
        n++;
    while (extra && extra[k])
        k++;
    env = calloc(n + k + 1, sizeof *env);
    if (!env)
        return NULL;
    for (i = 0, j = 0; i < n; i++) {
        size_t m, nl = strcspn(environ[i], "=");
        int dup = 0;
        for (m = 0; m < k; m++)
            if (strncmp(extra[m], environ[i], nl) == 0 && extra[m][nl] == '=')
                dup = 1;
        if (!dup)
            env[j++] = environ[i];
    }
    for (i = 0; i < k; i++)
        env[j++] = (char *)extra[i];
    env[j] = NULL;
    return env;
}

static void close_from(int first)
{
#if defined(__linux__) && defined(SYS_close_range)
    if (syscall(SYS_close_range, (unsigned)first, ~0u, 0) == 0)
        return;
#endif
    {
        long max = sysconf(_SC_OPEN_MAX);
        int fd;
        if (max < 0 || max > 65536)
            max = 65536;
        for (fd = first; fd < max; fd++)
            close(fd);
    }
}

plat_proc *plat_proc_start(const char *const *argv, const char *const *env, int pipes,
                           char *err, size_t errlen)
{
    char path[PATH_MAX];
    int in[2] = {-1, -1}, out[2] = {-1, -1}, ep[2] = {-1, -1};
    int child_err = 0;
    char **envp;
    plat_proc *p;
    pid_t pid;
    ssize_t r;

    if (err && errlen)
        err[0] = 0;
    if (!argv || !argv[0] || find_program(argv[0], path, sizeof path) != 0) {
        if (err && errlen)
            snprintf(err, errlen, "%s: not found", argv && argv[0] ? argv[0] : "?");
        return NULL;
    }
    p = calloc(1, sizeof *p);
    envp = merged_env(env);
    if (!p || !envp)
        goto fail;
    p->in = p->out = -1;
    if ((pipes && (pipe(in) < 0 || pipe(out) < 0)) || pipe(ep) < 0)
        goto fail;
    if (pipes) {        /* our ends stay out of other children */
        fcntl(in[1], F_SETFD, FD_CLOEXEC);
        fcntl(out[0], F_SETFD, FD_CLOEXEC);
    }
    fcntl(ep[0], F_SETFD, FD_CLOEXEC);
    fcntl(ep[1], F_SETFD, FD_CLOEXEC);
    pid = fork();
    if (pid < 0)
        goto fail;
    if (pid == 0) {
        /* child: only async-signal-safe calls from here */
        int nul, e;
        sigset_t none;
        setsid();
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        signal(SIGPIPE, SIG_DFL);
        if (pipes) {
            dup2(in[0], 0);
            dup2(out[1], 1);
            dup2(out[1], 2);
        } else if ((nul = open("/dev/null", O_RDWR)) >= 0) {
            dup2(nul, 0);
            dup2(nul, 1);
            dup2(nul, 2);
        }
        if (ep[1] != 3) {
            dup2(ep[1], 3);
            ep[1] = 3;
        }
        fcntl(3, F_SETFD, FD_CLOEXEC);
        close_from(4);
        execve(path, (char *const *)argv, envp);
        e = errno;
        if (write(3, &e, sizeof e) < 0) {
            /* nothing more to do */
        }
        _exit(127);
    }
    close(ep[1]);
    ep[1] = -1;
    do
        r = read(ep[0], &child_err, sizeof child_err);
    while (r < 0 && errno == EINTR);
    close(ep[0]);
    ep[0] = -1;
    if (r == (ssize_t)sizeof child_err) {
        waitpid(pid, NULL, 0);
        if (err && errlen)
            snprintf(err, errlen, "%s: %s", path, strerror(child_err));
        goto fail_quiet;
    }
    p->pid = pid;
    if (pipes) {
        close(in[0]);
        close(out[1]);
        p->in = in[1];
        p->out = out[0];
    }
    free(envp);
    return p;

fail:
    if (err && errlen && !err[0])
        snprintf(err, errlen, "%s: %s", path, strerror(errno));
fail_quiet:
    if (in[0] >= 0) close(in[0]);
    if (in[1] >= 0) close(in[1]);
    if (out[0] >= 0) close(out[0]);
    if (out[1] >= 0) close(out[1]);
    if (ep[0] >= 0) close(ep[0]);
    if (ep[1] >= 0) close(ep[1]);
    free(envp);
    free(p);
    return NULL;
}

long plat_proc_read(plat_proc *p, void *buf, size_t n)
{
    ssize_t r;
    if (p->out < 0)
        return 0;
    do
        r = read(p->out, buf, n);
    while (r < 0 && errno == EINTR);
    return r < 0 ? -1 : (long)r;
}

long plat_proc_write(plat_proc *p, const void *buf, size_t n)
{
    size_t done = 0;
    if (p->in < 0)
        return -1;
    while (done < n) {
        ssize_t r = write(p->in, (const char *)buf + done, n - done);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;      /* EPIPE: SIGPIPE is ignored by plat_stop_watch / the GUI */
        }
        done += (size_t)r;
    }
    return (long)done;
}

void plat_proc_close_stdin(plat_proc *p)
{
    if (p->in >= 0) {
        close(p->in);
        p->in = -1;
    }
}

static int exit_code(int st)
{
    if (WIFEXITED(st))
        return WEXITSTATUS(st);
    if (WIFSIGNALED(st))
        return 128 + WTERMSIG(st);
    return -1;
}

int plat_proc_wait(plat_proc *p)
{
    int st;
    pid_t r;
    if (p->pid <= 0)
        return -1;
    do
        r = waitpid(p->pid, &st, 0);
    while (r < 0 && errno == EINTR);
    p->pid = 0;
    return r < 0 ? -1 : exit_code(st);
}

void plat_proc_terminate(plat_proc *p)
{
    pid_t pid = p->pid;         /* 0 once plat_proc_wait has reaped it */
    if (pid > 0)
        kill(pid, SIGTERM);
}

void plat_proc_kill(plat_proc *p)
{
    pid_t pid = p->pid;
    if (pid > 0)
        kill(pid, SIGKILL);
}

void plat_proc_show(plat_proc *p)
{
    pid_t pid = p->pid;
    if (pid > 0)
        kill(pid, SIGUSR2);
}

void plat_proc_free(plat_proc *p)
{
    if (!p)
        return;
    plat_proc_close_stdin(p);
    if (p->out >= 0)
        close(p->out);
    free(p);
}

int plat_run_capture(const char *const *argv, char *out, size_t cap, unsigned timeout_ms)
{
    char err[64];
    plat_proc *p = plat_proc_start(argv, NULL, 1, err, sizeof err);
    uint64_t end = plat_now_ms() + timeout_ms;
    size_t len = 0;
    int code = -1, st;
    if (cap)
        out[0] = 0;
    if (!p)
        return -1;
    plat_proc_close_stdin(p);
    for (;;) {
        struct pollfd pf;
        char tmp[512];
        ssize_t r;
        uint64_t now = plat_now_ms();
        if (now >= end)
            break;
        pf.fd = p->out;
        pf.events = POLLIN;
        if (poll(&pf, 1, (int)(end - now)) <= 0)
            continue;
        r = read(p->out, tmp, sizeof tmp);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0) {
            /* output ended: wait for it to exit (within the same time) */
            while (plat_now_ms() < end) {
                pid_t w = waitpid(p->pid, &st, WNOHANG);
                if (w == p->pid) {
                    code = exit_code(st);
                    p->pid = 0;
                    break;
                }
                if (w < 0 && errno != EINTR)
                    break;
                plat_sleep_ms(5);
            }
            break;
        }
        if (cap && len + 1 < cap) {
            size_t n = (size_t)r < cap - 1 - len ? (size_t)r : cap - 1 - len;
            memcpy(out + len, tmp, n);
            len += n;
            out[len] = 0;
        }
    }
    if (p->pid > 0) {               /* took too long: stop it */
        kill(p->pid, SIGKILL);
        waitpid(p->pid, NULL, 0);
        code = -1;
    }
    plat_proc_free(p);
    return code;
}

int plat_exe_dir(char *out, size_t cap)
{
    char path[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", path, sizeof path - 1);
    char *slash;
    if (n <= 0)
        return -1;
    path[n] = 0;
    slash = strrchr(path, '/');
    if (!slash)
        return -1;
    *slash = 0;
    if (strlen(path) >= cap)
        return -1;
    strcpy(out, path[0] ? path : "/");
    return 0;
}

static void *reap_thread(void *arg)
{
    plat_proc *p = arg;
    plat_proc_wait(p);
    plat_proc_free(p);
    return NULL;
}

/* Start a desktop helper and collect it when it's done (no zombie). */
static int run_detached(const char *const *argv)
{
    pthread_t th;
    plat_proc *p = plat_proc_start(argv, NULL, 0, NULL, 0);
    if (!p)
        return -1;
    if (pthread_create(&th, NULL, reap_thread, p) != 0)
        return 0;           /* runs anyway; it just stays a zombie until we quit */
    pthread_detach(th);
    return 0;
}

int plat_open_folder(const char *path)
{
    const char *argv[] = {"xdg-open", path, NULL};
    return run_detached(argv);
}

int plat_open_url(const char *url)
{
    const char *argv[] = {"xdg-open", url, NULL};
    return run_detached(argv);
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

/* Windows only */
int plat_firewall_state(const char *gui, const char *engine)
{
    (void)gui;
    (void)engine;
    return PLAT_FW_FINE;
}

int plat_firewall_allow(void)
{
    return -1;
}

int plat_firewall_apply(const char *gui, const char *engine)
{
    (void)gui;
    (void)engine;
    return -1;
}

int plat_data_skipped(void) { return 0; }

int plat_user_dir(char *out, size_t cap)
{
    (void)out;
    (void)cap;
    return -1;
}

void plat_udp_burst(plat_sock s)
{
    int n = 1024 * 1024;        /* the system trims it to its own limit */
    setsockopt((int)s, SOL_SOCKET, SO_SNDBUF, &n, sizeof n);
    setsockopt((int)s, SOL_SOCKET, SO_RCVBUF, &n, sizeof n);
}
