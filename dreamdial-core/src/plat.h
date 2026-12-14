/* plat.h - the little the core needs from the OS: clock, non-blocking
 * sockets, and waiting on them. plat_posix.c (Linux) and plat_win32.c
 * (Windows 7+, later XP) implement it.
 *
 * Addresses and ports are host byte order everywhere in this API. */
#ifndef DPC_PLAT_H
#define DPC_PLAT_H

#include <stddef.h>
#include <stdint.h>

typedef intptr_t plat_sock;
#define PLAT_BADSOCK ((plat_sock)-1)

int plat_init(void);
uint64_t plat_now_ms(void);           /* monotonic */
uint32_t plat_random32(void);

/* TCP client: starts a non-blocking connect. Returns PLAT_BADSOCK on
 * immediate failure. Completion shows up as writable; check
 * plat_connect_error() then. */
plat_sock plat_tcp_connect(uint32_t ip, uint16_t port);
int plat_connect_error(plat_sock s);  /* 0 = connected */

/* TCP server on all addresses, port (inbound game ports). Returns
 * PLAT_BADSOCK if the port is busy. New connections show up as readable. */
plat_sock plat_tcp_listen(uint16_t port);
/* Non-blocking accept: the new connected socket (TCP_NODELAY, non-blocking)
 * and the caller's address, or PLAT_BADSOCK if none is waiting. */
plat_sock plat_tcp_accept(plat_sock ls, uint32_t *ip, uint16_t *port);

/* This end's address of a connected socket (the PC's LAN address as the
 * router sees it). 0 if unknown. */
uint32_t plat_sock_local_ip(plat_sock s);

/* This PC's address the OS would use to reach ip (a UDP "connect", nothing
 * is sent). 0 if there is no route. */
uint32_t plat_local_ip_towards(uint32_t ip);

/* UDP socket bound to port (0 = any). *bound gets the actual port. */
plat_sock plat_udp_open(uint16_t port, uint16_t *bound);

/* ICMP echo socket (Linux "ping socket", no root needed when the distro
 * allows it). Returns PLAT_BADSOCK if not available. */
plat_sock plat_icmp_open(void);

/* All return bytes moved, 0 for orderly close (recv only), PLAT_AGAIN when
 * it would block, or PLAT_ERR. */
#define PLAT_AGAIN (-2)
#define PLAT_ERR (-1)
long plat_send(plat_sock s, const void *p, size_t n);
long plat_recv(plat_sock s, void *p, size_t n);
long plat_sendto(plat_sock s, const void *p, size_t n, uint32_t ip, uint16_t port);
long plat_recvfrom(plat_sock s, void *p, size_t n, uint32_t *ip, uint16_t *port);
void plat_shutdown_wr(plat_sock s);
void plat_close(plat_sock s);

/* Wait for sockets. */
#define PLAT_READ 1
#define PLAT_WRITE 2
typedef struct {
    plat_sock s;
    int want;     /* PLAT_READ | PLAT_WRITE */
    int got;      /* filled in; PLAT_READ also on error/hang-up */
} plat_pollent;
/* Returns number of ready entries, 0 on timeout, -1 on error. */
int plat_poll(plat_pollent *e, size_t n, int timeout_ms);

/* ---- serial port (the modem) ---- */
typedef struct plat_serial plat_serial;
/* Raw 8N1, no flow control change (like pppd without crtscts), exclusive.
 * On failure returns NULL and puts a reason in err. */
plat_serial *plat_serial_open(const char *path, unsigned baud, char *err, size_t errlen);
long plat_serial_read(plat_serial *s, void *p, size_t n);        /* non-blocking */
long plat_serial_write(plat_serial *s, const void *p, size_t n); /* non-blocking, may be partial */
int plat_serial_carrier(plat_serial *s);    /* DCD: 1 on, 0 off, -1 unknown */
void plat_serial_flush_input(plat_serial *s);
void plat_serial_close(plat_serial *s);

/* A connected pair of non-blocking stream sockets on this PC (POSIX:
 * socketpair; Windows: loopback TCP). The softmodem's DSP thread talks to
 * the PPP event loop through one. 0 = ok, -1 = failed. */
int plat_sockpair(plat_sock out[2]);
/* A "serial port" backed by one end of a plat_sockpair (it takes ownership
 * of s), so link_run can run PPP over a softmodem. carrier(ctx) gives the
 * modem's carrier (1 on, 0 off, -1 unknown); NULL = always unknown. The
 * other end closing reads as PLAT_ERR. */
plat_serial *plat_serial_from_sock(plat_sock s, int (*carrier)(void *ctx), void *ctx);

/* plat_poll plus the serial port (ser may be NULL). *ser_got gets
 * PLAT_READ / PLAT_WRITE. */
int plat_poll_serial(plat_pollent *e, size_t n, plat_serial *ser, int ser_want,
                     int *ser_got, int timeout_ms);

/* ---- stopping ---- */
/* Ctrl+C / SIGTERM (console close on Windows) and, if watch_stdin, a
 * "stop" line or end of stdin (how the GUI stops us) set the stop flag. */
void plat_stop_watch(int watch_stdin);
int plat_stop_requested(void);
void plat_request_stop(void);
void plat_stop_clear(void);     /* tests */

void plat_sleep_ms(unsigned ms);

/* One worker thread (the softmodem's DSP thread). The thread may ask for a
 * higher scheduling priority (plat_thread_realtime: 1 = got it, 0 = not
 * allowed, which is fine). Returns NULL if it could not start. */
typedef struct plat_thread plat_thread;
plat_thread *plat_thread_start(void (*fn)(void *ctx), void *ctx);
void plat_thread_join(plat_thread *t);   /* waits for it and frees it */
int plat_thread_realtime(void);          /* called from inside the thread */

/* ---- files (the VMU save folder) ---- */
#ifdef _WIN32
#define PLAT_DIRSEP '\\'
#else
#define PLAT_DIRSEP '/'
/* ---- for the HTTPS client ---- */
/* The OS's DNS servers (IPv4, host order), up to max. Returns how many. */
size_t plat_system_dns(uint32_t *out, size_t max);
/* The OS's trusted root certificates. fn gets each blob, which is either a
 * PEM bundle (NUL-terminated, n counts the NUL, as mbedTLS wants) or one DER
 * certificate. Returns how many blobs, 0 if none were found. Linux: the
 * distro bundle file (SSL_CERT_FILE overrides). Windows: the ROOT store. */
int plat_ca_certs(void (*fn)(void *ctx, const uint8_t *data, size_t n), void *ctx);

/* This PC's MAC address for its default Dreamcast Now ID, picked like
 * Python's uuid.getnode() (so dreamdial_engine.py and this program report the
 * same ID): the first factory-assigned (universally administered) address
 * in interface order, else the first non-zero one. -1 if none. */
int plat_mac(uint8_t out[6]);

#endif
int plat_mkdir(const char *path);             /* 0 = made or already there */
/* fn gets each entry name in dir (not "." / ".."); -1 if dir can't be read. */
int plat_list_dir(const char *dir, void (*fn)(void *ctx, const char *name), void *ctx);
int plat_replace_file(const char *from, const char *to);   /* rename, over an existing file */
int64_t plat_file_mtime(const char *path);    /* seconds since 1970; -1 = missing */

/* ---- for the HTTPS client ---- */
/* The OS's DNS servers (IPv4, host order), up to max. Returns how many. */
size_t plat_system_dns(uint32_t *out, size_t max);
/* The OS's trusted root certificates. fn gets each blob, which is either a
 * PEM bundle (NUL-terminated, n counts the NUL, as mbedTLS wants) or one DER
 * certificate. Returns how many blobs, 0 if none were found. Linux: the
 * distro bundle file (SSL_CERT_FILE overrides). Windows: the ROOT store. */
int plat_ca_certs(void (*fn)(void *ctx, const uint8_t *data, size_t n), void *ctx);

/* This PC's MAC address for its default Dreamcast Now ID, picked like
 * Python's uuid.getnode() (so dreamdial_engine.py and this program report the
 * same ID): the first factory-assigned (universally administered) address
 * in interface order, else the first non-zero one. -1 if none. */
int plat_mac(uint8_t out[6]);

#endif
