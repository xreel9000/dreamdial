/* SPDX-License-Identifier: MPL-2.0 */
/* plat.h - the little the core needs from the OS: clock, non-blocking
 * sockets, and waiting on them. plat_posix.c (Linux) and plat_win32.c
 * (Windows 7+; XP experimental) implement it.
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

/* The networks this PC is plugged into (its address + mask on each; no
 * loopback, nothing that is down). How many. */
typedef struct {
    uint32_t ip, mask;
} plat_lan;
int plat_lans(plat_lan *out, int max);

/* The network card address of a device on this network the PC has just talked
 * to (the OS's ARP table). 0 = ok, -1 = not known. */
int plat_arp_mac(uint32_t ip, uint8_t mac[6]);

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
/* why the last plat_serial_open failed, to tell the user what to do */
enum { PLAT_OPEN_OTHER = 0, PLAT_OPEN_BUSY, PLAT_OPEN_GONE, PLAT_OPEN_DENIED };
int plat_serial_open_why(void);
long plat_serial_read(plat_serial *s, void *p, size_t n);        /* non-blocking */
long plat_serial_write(plat_serial *s, const void *p, size_t n); /* non-blocking, may be partial */
int plat_serial_carrier(plat_serial *s);    /* DCD: 1 on, 0 off, -1 unknown */
long plat_serial_write_wait(plat_serial *s, const void *p, size_t n);   /* before the call only */
/* Modems the system sees (USB and PCI; on Windows also every modem it has
 * installed), with or without a driver, so the user can tell which COM port /
 * tty is which and read a driverless modem's ID. */
typedef struct {
    char name[96];          /* the system's name for it ("Lenovo USB Modem") */
    char port[48];          /* "COM3" / "/dev/ttyACM0"; "" = none (no driver yet) */
    char bus[8];            /* "USB", "PCI", "" = other (serial port, ISA ...) */
    unsigned vid, pid;      /* USB vendor/product, PCI vendor/device; 0 = unknown */
    int has_driver;
    int denied;             /* Linux, USB: this user may not use the USB device itself */
    int is_modem;           /* the system or its USB class says modem: not just any serial adapter */
} plat_usb_modem;
int plat_usb_modems(plat_usb_modem *out, int max);     /* count found */
/* 1 if two port names are the same port: "COM3" and "\\.\COM3" are (and on
 * Windows case doesn't matter) */
int plat_same_port(const char *a, const char *b);

const char *plat_serial_detail(plat_serial *s, char *buf, size_t n);   /* for a stuck-write warning */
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
/* in-game browser redirect: web pages (and sites that no longer exist) open the VMU page (--dead-sites-to-vmu, or the
 * GUI's "dead-sites 0/1" stdin lines during a run) */
void plat_set_dead_sites(int on);
int plat_dead_sites(void);
/* the VMU page's pictures: 1 = 2D drawings, 0 = photos (--vmu-photos, or the GUI's
 * "vmu-2d 0/1" stdin lines during a run) */
void plat_set_vmu_2d(int on);
int plat_vmu_2d(void);
/* the same page in blue, like the app: --vmu-blue, "vmu-blue 0/1" */
void plat_set_vmu_blue(int on);
int plat_vmu_blue(void);
/* a line test asked for during a call: "line-test reneg" / "line-test retrain" on stdin (the GUI),
 * or SIGUSR1 / SIGUSR2 (POSIX). Returns 1 = rate renegotiation, 2 = full retrain, 0 = none,
 * and clears it. */
void plat_set_line_test(int kind);
int plat_take_line_test(void);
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

/* ---- for the GUI backend (dreamdial-gui) ---- */
/* TCP server on 127.0.0.1 only; port 0 = any free one. *bound gets the port.
 * Not inherited by child processes. */
plat_sock plat_tcp_listen_local(uint16_t port, uint16_t *bound);
/* The same on one address of this PC (the phone adapter fetches its new
 * settings from us on the home network). */
plat_sock plat_tcp_listen_on(uint32_t ip, uint16_t port, uint16_t *bound);

typedef struct plat_mutex plat_mutex;
plat_mutex *plat_mutex_new(void);
void plat_mutex_lock(plat_mutex *m);
void plat_mutex_unlock(plat_mutex *m);
void plat_mutex_free(plat_mutex *m);

/* A child program. argv[0] is its path (a bare name is looked up in PATH).
 * env: extra "NAME=value" entries on top of ours (NULL-terminated, may be
 * NULL): secrets go there, never on the command line. pipes = 1: its stdin
 * and stdout (stderr too) are pipes to us; 0: they go to the null device.
 * It runs in its own session / process group (a signal to ours doesn't hit
 * it) and without a console window. NULL + err on failure. */
typedef struct plat_proc plat_proc;
plat_proc *plat_proc_start(const char *const *argv, const char *const *env, int pipes,
                           char *err, size_t errlen);
long plat_proc_read(plat_proc *p, void *buf, size_t n);   /* blocking; 0 = its output ended */
long plat_proc_write(plat_proc *p, const void *buf, size_t n);   /* -1 = failed */
void plat_proc_close_stdin(plat_proc *p);
int plat_proc_wait(plat_proc *p);      /* blocking; its exit code (killed: 128 + signal) */
void plat_proc_free(plat_proc *p);     /* after wait (or to leave it running unwatched) */
/* Ask it to end (POSIX SIGTERM, Windows TerminateProcess). Safe from another
 * thread while one waits for it, and after it has ended. */
void plat_proc_terminate(plat_proc *p);
void plat_proc_kill(plat_proc *p);          /* one that ignores terminate */
/* Ask our own window program to come to the front (POSIX SIGUSR2, which it must
 * handle by then; Windows: nothing, see gui_main.c). */
void plat_proc_show(plat_proc *p);
/* Run argv, wait at most timeout_ms; its output (stdout + stderr) into out
 * (NUL-terminated, cut at cap). Returns the exit code, -1 if it couldn't run
 * or took too long (then it is killed). */
int plat_run_capture(const char *const *argv, char *out, size_t cap, unsigned timeout_ms);
/* 1 if name runs as a program (in PATH when it has no directory part). */
int plat_have_program(const char *name);

/* The folder this program's file is in, without the trailing separator. */
int plat_exe_dir(char *out, size_t cap);
/* Show a folder in the file manager / open a web address in the browser.
 * 0 = asked the desktop to do it. */
int plat_open_folder(const char *path);
int plat_open_url(const char *url);

/* Windows: the folder for our settings, saves and logs: data\ next to the
 * program when it's there and can be written (portable), else
 * %LOCALAPPDATA%\DreamDial (XP: %APPDATA%). -1 = none (always on Linux). */
int plat_user_dir(char *out, size_t cap);
/* 1 = the data\ folder is there but can't be written, so plat_user_dir gave the other one */
int plat_data_skipped(void);

/* Room for a burst of small messages to many addresses. Windows' default is
 * 8 KB, and a message to an address where nobody answers stays in there until
 * the PC gives up on it. */
void plat_udp_burst(plat_sock s);

/* ---- Windows' own firewall ----
 * Calls from a phone adapter come in from the network, and the adapter fetches
 * its settings from us. Windows asks once per program; "Cancel" leaves a block
 * behind and it never asks again. */
enum {
    PLAT_FW_FINE = 0,           /* allowed on every network, turned off, or not Windows' firewall */
    PLAT_FW_PRIVATE,            /* allowed, but not on networks Windows calls public */
    PLAT_FW_ASK,                /* nothing decided yet: Windows will ask, or block silently */
    PLAT_FW_BLOCKED             /* a rule blocks us */
};
/* engine = path of dreamdial-core (takes calls: UDP); gui = our own (TCP). */
int plat_firewall_state(const char *gui, const char *engine);
/* Ask for admin rights (Windows' own question) and let both programs in: runs
 * ourselves with --allow-firewall and waits. 0, -1 = refused or failed. */
int plat_firewall_allow(void);
/* What that copy does: replaces our rules. 0 / -1. */
int plat_firewall_apply(const char *gui, const char *engine);
#ifdef _WIN32
/* One of Windows' stored rules (v2.30|Action=Allow|...): what it says about
 * program exe for protocol proto (6 TCP, 17 UDP): a PLAT_FW_*, ASK = nothing. */
int plat_firewall_rule(const char *rule, const char *exe, int proto);
#endif

/* ---- files (the VMU save folder) ---- */
#ifdef _WIN32
#define PLAT_DIRSEP '\\'
#else
#define PLAT_DIRSEP '/'
#endif
int plat_mkdir(const char *path);             /* 0 = made or already there */
int plat_mkdirs(const char *path);            /* the same, parents too (mkdir -p) */
int plat_rmdir(const char *path);             /* an empty folder; 0 = gone */
/* fn gets each entry name in dir (not "." / ".."); -1 if dir can't be read. */
int plat_list_dir(const char *dir, void (*fn)(void *ctx, const char *name), void *ctx);
int plat_replace_file(const char *from, const char *to);   /* rename, over an existing file */
/* A file one running program holds at a time (made when missing, let go when the
 * program ends, however it ends). NULL = not ours: *busy says another one has it,
 * else it couldn't be made. note = what the file says to that other program. */
typedef struct plat_lock plat_lock;
plat_lock *plat_lock_file(const char *path, int *busy);
int plat_lock_note(plat_lock *l, const char *note);
void plat_lock_free(plat_lock *l);
int64_t plat_file_mtime(const char *path);    /* seconds since 1970; -1 = missing */
int plat_is_link(const char *path);           /* 1 = a symbolic link or junction, not followed */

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

/* The OS's own name lookup, IPv4 only (hosts file, mDNS like dreampi.local,
 * then DNS): the first address as text ("192.168.1.50"). Blocking: helper
 * threads only. 0 = found, -1 = not. */
int plat_resolve_ipv4(const char *host, char *out, size_t cap);

#endif
