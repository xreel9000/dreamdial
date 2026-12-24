/* SPDX-License-Identifier: MPL-2.0 */
/* callsound.c - see callsound.h. */
#include "callsound.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

size_t callsound_decode(callsound_rx *r, const uint8_t *p, size_t n, int16_t *out)
{
    size_t i, k = 0;
    for (i = 0; i < n; i++) {
        uint8_t b = p[i];
        if (r->esc) {
            r->esc = 0;
            if (b != 0x19) {
                r->messages++;
                if ((b & 15) == 1)
                    r->level = b >> 4 & 7;
                continue;
            }
        } else if (b == 0x19) {
            r->esc = 1;
            continue;
        }
        if (r->have_hi)
            out[k++] = (int16_t)(uint16_t)(r->hi << 8 | b);
        r->hi = b;
        r->have_hi = !r->have_hi;
    }
    return k;
}

size_t callsound_halve(callsound_half *h, const int16_t *in, size_t n, int16_t *out)
{
    static double c[CALLSOUND_TAPS];
    size_t i, k = 0;
    int j;
    if (c[CALLSOUND_TAPS / 2] == 0.0) {     /* low-pass at 3.7 kHz, Hamming window */
        double sum = 0.0;
        for (j = 0; j < CALLSOUND_TAPS; j++) {
            double t = j - CALLSOUND_TAPS / 2, w = 0.54 - 0.46 * cos(6.283185307179586 * j / (CALLSOUND_TAPS - 1));
            double fc = 2.0 * 3700.0 / 16000.0;
            c[j] = w * (t == 0.0 ? fc : sin(3.141592653589793 * fc * t) / (3.141592653589793 * t));
            sum += c[j];
        }
        for (j = 0; j < CALLSOUND_TAPS; j++)
            c[j] /= sum;
    }
    for (i = 0; i < n; i++) {
        h->z[h->at] = in[i];
        h->at = (h->at + 1) % CALLSOUND_TAPS;
        h->odd = !h->odd;
        if (!h->odd) {
            double v = 0.0;
            for (j = 0; j < CALLSOUND_TAPS; j++)
                v += c[j] * h->z[(h->at + j) % CALLSOUND_TAPS];
            out[k++] = (int16_t)lrint(v > 32767.0 ? 32767.0 : v < -32768.0 ? -32768.0 : v);
        }
    }
    return k;
}

static int16_t clip(double v)
{
    return (int16_t)lrint(v > 32767.0 ? 32767.0 : v < -32768.0 ? -32768.0 : v);
}

void callsound_even(callsound_level *l, int volume, int16_t *v, size_t n)
{
    double cap = volume <= 1 ? 1200.0 : volume >= 3 ? 5000.0 : 2500.0;
    size_t i;
    if (l->n == 0)
        l->gain = 1.0;
    for (i = 0; i < n; i++, l->n++) {
        double y = v[i] - l->x + 0.95 * l->y, want;     /* no hum, no offset: from 65 Hz up */
        l->x = v[i];
        l->y = y;
        l->power += (y * y - l->power) / 80.0;          /* 10 ms */
        want = cap / (sqrt(l->power) + 1.0);
        if (want > 1.0)
            want = 1.0;
        l->gain += (want - l->gain) * (want < l->gain ? 0.05 : 0.0005);
        y *= l->gain;
        if (l->n < 5600)                                /* picking up the line: a loud thump */
            y = 0.0;
        else if (l->n < 6000)
            y *= (double)(l->n - 5600) / 400.0;
        v[i] = clip(y > 3.0 * cap ? 3.0 * cap : y < -3.0 * cap ? -3.0 * cap : y);
    }
}

#ifdef DPC_CALLSOUND

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libusb.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "../app/log.h"
#include "../platform/plat.h"
#include "modem.h"

#define EP_IN 0x83
#define EP_OUT 0x03
#define MODE_SOUND 2                /* the USB configuration with the channel */
#define READ_LEN 512
#define WAV_MAX (16000u * 2 * 900)  /* 15 minutes a file */

static struct {
    libusb_context *usb;
    libusb_device_handle *h;
    int iface, volume;
    pthread_t th;
    volatile int run, new_call;
    char listen[300], wav_dir[512];
    int fd;
    uint64_t retry;
    FILE *wav;
    uint32_t wav_n;
} S;

static int known(unsigned vid, unsigned pid)
{
    return (vid == 0x17ef && pid == 0x7000) || (vid == 0x0803 && pid == 0x3095) ||
           (vid == 0x0572 && ((pid >= 0x1320 && pid <= 0x1324) || pid == 0x1328 || pid == 0x1329 || pid == 0x1340 ||
                              pid == 0x1348 || pid == 0x1349));
}

static int read_num(const char *dir, const char *name)
{
    char p[PATH_MAX + 40], b[16] = "";
    FILE *f;
    snprintf(p, sizeof p, "%s/%s", dir, name);
    if (!(f = fopen(p, "r")))
        return -1;
    if (!fgets(b, sizeof b, f))
        b[0] = 0;
    fclose(f);
    return b[0] ? atoi(b) : -1;
}

/* the USB device's folder in /sys, from its tty */
static int usb_dir(const char *port, char out[PATH_MAX])
{
    char real[PATH_MAX], p[PATH_MAX + 40], *sl;
    const char *name;
    if (!realpath(port, real))
        return -1;
    name = strrchr(real, '/');
    snprintf(p, sizeof p, "/sys/class/tty/%s/device", name ? name + 1 : real);
    if (!realpath(p, out) || !(sl = strrchr(out, '/')))
        return -1;
    *sl = 0;                        /* from the interface to the device */
    return read_num(out, "busnum") > 0 ? 0 : -1;
}

/* the tty that belongs to the device now: interfaces are <device>:<config>.<n> */
static int find_tty(const char *dir, char *out, size_t cap)
{
    const char *base = strrchr(dir, '/') + 1;
    DIR *d = opendir(dir);
    struct dirent *e, *t;
    int found = -1;
    while (d && found && (e = readdir(d)) != NULL) {
        char p[PATH_MAX + 300];
        DIR *td;
        if (strncmp(e->d_name, base, strlen(base)) || !strchr(e->d_name, ':'))
            continue;
        snprintf(p, sizeof p, "%s/%s/tty", dir, e->d_name);
        if (!(td = opendir(p)))
            continue;
        while ((t = readdir(td)) != NULL)
            if (!strncmp(t->d_name, "tty", 3)) {
                snprintf(out, cap, "/dev/%s", t->d_name);
                found = 0;
            }
        closedir(td);
    }
    if (d)
        closedir(d);
    return found;
}

/* the interface with the sound channel in configuration MODE_SOUND, or -1 */
static int sound_iface(libusb_device *dev)
{
    struct libusb_config_descriptor *c;
    int i, k, r = -1;
    if (libusb_get_config_descriptor_by_value(dev, MODE_SOUND, &c) != 0)
        return -1;
    for (i = 0; i < c->bNumInterfaces; i++) {
        const struct libusb_interface_descriptor *a = c->interface[i].altsetting;
        int in = 0, out = 0;
        for (k = 0; k < a->bNumEndpoints; k++) {
            in |= a->endpoint[k].bEndpointAddress == EP_IN && (a->endpoint[k].bmAttributes & 3) == 2;
            out |= a->endpoint[k].bEndpointAddress == EP_OUT && (a->endpoint[k].bmAttributes & 3) == 2;
        }
        if (in && out)
            r = a->bInterfaceNumber;
    }
    libusb_free_config_descriptor(c);
    return r;
}

static void le(uint8_t *p, uint32_t v, int n)
{
    while (n--) {
        *p++ = (uint8_t)v;
        v >>= 8;
    }
}

static void wav_head(void)
{
    uint8_t h[44] = "RIFF....WAVEfmt ";
    le(h + 4, 36 + S.wav_n, 4);
    le(h + 16, 16, 4);
    le(h + 20, 1, 2);
    le(h + 22, 1, 2);
    le(h + 24, 16000, 4);
    le(h + 28, 32000, 4);
    le(h + 32, 2, 2);
    le(h + 34, 16, 2);
    memcpy(h + 36, "data", 4);
    le(h + 40, S.wav_n, 4);
    rewind(S.wav);
    fwrite(h, 1, sizeof h, S.wav);
}

static void wav_close(void)
{
    if (S.wav) {
        wav_head();
        fclose(S.wav);
        S.wav = NULL;
    }
}

static void wav_write(const int16_t *v, size_t n)
{
    if (S.new_call) {
        S.new_call = 0;
        wav_close();
        S.wav_n = 0;
    }
    if (!S.wav_dir[0] || !n || S.wav_n >= WAV_MAX)
        return;
    if (!S.wav) {
        char p[700], sp[700], when[32];
        time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(when, sizeof when, "%Y-%m-%d-%H-%M-%S", &tm);
        snprintf(p, sizeof p, "%s/%.10s", S.wav_dir, when);     /* a folder per day, like the logs */
        plat_mkdirs(p);
        snprintf(p, sizeof p, "%s/%.10s/modem-sound-%s.wav", S.wav_dir, when, when + 11);
        if (!(S.wav = fopen(p, "wb"))) {
            dpc_log(LOG_WARN, "Can't save the modem's sound in %s", p);
            S.wav_dir[0] = 0;
            return;
        }
        dpc_log(LOG_TECH, "Saving the modem's sound in %s", dpc_short_path(p, sp, sizeof sp));
        wav_head();
    }
    fwrite(v, 2, n, S.wav);         /* our CPUs are little-endian, like WAV */
    S.wav_n += (uint32_t)n * 2;
}

/* like softcall.c's speaker: no reader = try again in a second, full = dropped */
static void play(const int16_t *v, size_t n)
{
    if (!S.listen[0] || !n)
        return;
    if (S.fd < 0) {
        if (plat_now_ms() < S.retry)
            return;
        S.retry = plat_now_ms() + 1000;
        if ((S.fd = open(S.listen, O_WRONLY | O_NONBLOCK | O_CLOEXEC)) < 0)
            return;
    }
    if (write(S.fd, v, n * 2) < 0 && errno != EAGAIN) {
        close(S.fd);
        S.fd = -1;
    }
}

static void *reader(void *arg)
{
    callsound_rx rx;
    callsound_half half;
    callsound_level lv;
    uint8_t b[READ_LEN];
    int16_t v[READ_LEN / 2 + 1], o[READ_LEN / 4 + 2];
    uint64_t heard = 0;
    int level = -1, bad = 0;
    unsigned long total = 0;
    (void)arg;
    memset(&rx, 0, sizeof rx);
    memset(&half, 0, sizeof half);
    memset(&lv, 0, sizeof lv);
    rx.level = -1;
    while (S.run) {
        int got = 0, r = libusb_bulk_transfer(S.h, EP_IN, b, sizeof b, &got, 100);
        size_t n;
        if (r == LIBUSB_ERROR_PIPE)
            libusb_clear_halt(S.h, EP_IN);
        if (r != 0 && r != LIBUSB_ERROR_TIMEOUT && (r == LIBUSB_ERROR_NO_DEVICE || ++bad > 20)) {
            dpc_log(LOG_DEBUG, "The modem's sound stopped: %s", libusb_error_name(r));
            break;
        }
        if (got <= 0)
            continue;
        bad = 0;
        if (!total)
            dpc_log(LOG_DEBUG, "The modem is sending its sound");
        total += (unsigned long)got;
        n = callsound_decode(&rx, b, (size_t)got, v);
        if (rx.level != level) {
            level = rx.level;
            dpc_log(LOG_DEBUG, "Modem speaker level: %d", level);
        }
        wav_write(v, n);
        if (plat_now_ms() - heard > 1000)       /* it picks up the line again */
            lv.n = 0;
        heard = plat_now_ms();
        n = callsound_halve(&half, v, n, o);
        callsound_even(&lv, S.volume, o, n);
        play(o, n);
    }
    dpc_log(LOG_DEBUG, "Modem sound: %lu bytes, %lu messages", total, rx.messages);
    return NULL;
}

/* to the USB configuration with the channel; the kernel's driver lets go and comes back */
static int switch_mode(const char *dir, char *err, size_t errcap)
{
    int i, r, n = read_num(dir, "bNumInterfaces");
    for (i = 0; i < n; i++) {
        r = libusb_detach_kernel_driver(S.h, i);
        if (r != 0 && r != LIBUSB_ERROR_NOT_FOUND)
            break;
    }
    r = libusb_set_configuration(S.h, MODE_SOUND);
    if (r != 0) {
        snprintf(err, errcap, "can't switch its USB mode: %s", libusb_error_name(r));
        for (i = 0; i < n; i++)
            libusb_attach_kernel_driver(S.h, i);
        return -1;
    }
    return 0;
}

int callsound_start(const char *port, int volume, const char *listen, const char *wav_dir, char *newport, size_t cap,
                    char *err, size_t errcap)
{
    char dir[PATH_MAX];
    libusb_device **list = NULL;
    ssize_t n, i;
    int bus, addr, r, moved = 0, got = 0;
    uint8_t on[2] = { 0x19, 0x01 };
    uint64_t until;

    memset(&S, 0, sizeof S);
    S.fd = -1;
    snprintf(newport, cap, "%s", port);
    snprintf(err, errcap, "not a modem with a sound channel");
    if (usb_dir(port, dir) != 0 || libusb_init(&S.usb) != 0)
        return -1;
    bus = read_num(dir, "busnum");
    addr = read_num(dir, "devnum");
    n = libusb_get_device_list(S.usb, &list);
    for (i = 0; i < n; i++) {
        struct libusb_device_descriptor d;
        if (libusb_get_bus_number(list[i]) != bus || libusb_get_device_address(list[i]) != addr ||
            libusb_get_device_descriptor(list[i], &d) != 0 || !known(d.idVendor, d.idProduct))
            continue;
        if ((S.iface = sound_iface(list[i])) < 0)
            break;
        if ((r = libusb_open(list[i], &S.h)) != 0) {
            S.h = NULL;
            snprintf(err, errcap, r == LIBUSB_ERROR_ACCESS ? "no permission for its USB device (install DreamDial's modem rule)" :
                     "%s", libusb_error_name(r));
        }
        break;
    }
    if (list)
        libusb_free_device_list(list, 1);
    if (!S.h)
        goto fail;
    if (read_num(dir, "bConfigurationValue") != MODE_SOUND) {
        if (switch_mode(dir, err, errcap) != 0)
            goto fail;
        moved = 1;
    }
    /* its port comes back, maybe under another name; udev then gives it to us */
    for (until = plat_now_ms() + 5000; plat_now_ms() < until; plat_sleep_ms(50))
        if (find_tty(dir, newport, cap) == 0 && access(newport, R_OK | W_OK) == 0) {
            until = 0;
            break;
        }
    if (until)
        dpc_log(LOG_WARN, "The modem's port didn't come back after switching its USB mode: unplug it and plug it back in");
    else if (moved) {
        /* it often misses the first command after the switch: small ones until it answers */
        uint64_t t0 = plat_now_ms(), again = 0;
        char e[100], in[256];
        size_t have = 0;
        plat_serial *p = plat_serial_open(newport, MODEM_SERIAL_SPEED, e, sizeof e);
        while (p && plat_now_ms() - t0 < 4000 && !plat_stop_requested()) {
            int ready;
            long k;
            if (plat_now_ms() >= again) {
                plat_serial_write(p, "AT\r", 3);
                again = plat_now_ms() + 300;
            }
            plat_poll_serial(NULL, 0, p, PLAT_READ, &ready, 50);
            if (have > sizeof in / 2)
                have = 0;
            k = plat_serial_read(p, in + have, sizeof in - 1 - have);
            if (k == PLAT_ERR)
                break;
            if (k > 0) {
                have += (size_t)k;
                in[have] = 0;
                if (strstr(in, "OK"))
                    break;
            }
        }
        if (p) {
            plat_sleep_ms(100);             /* answers to the earlier tries */
            plat_serial_flush_input(p);
            plat_serial_close(p);
        }
        dpc_log(LOG_DEBUG, "The modem answers again after %u ms", (unsigned)(plat_now_ms() - t0));
    }
    if ((r = libusb_claim_interface(S.h, S.iface)) != 0 ||
        (r = libusb_bulk_transfer(S.h, EP_OUT, on, 2, &got, 2000)) != 0) {
        snprintf(err, errcap, "can't open its sound channel: %s", libusb_error_name(r));
        goto fail;
    }
    snprintf(S.listen, sizeof S.listen, "%s", listen ? listen : "");
    snprintf(S.wav_dir, sizeof S.wav_dir, "%s", wav_dir ? wav_dir : "");
    S.volume = volume;
    S.run = 1;
    if (pthread_create(&S.th, NULL, reader, NULL) != 0) {
        S.run = 0;
        snprintf(err, errcap, "no thread");
        goto fail;
    }
    return 0;
fail:
    if (S.h)
        libusb_close(S.h);
    libusb_exit(S.usb);
    memset(&S, 0, sizeof S);
    return -1;
}

void callsound_new_call(void)
{
    S.new_call = 1;
}

/* The modem stays in this mode (its port works the same) until it's unplugged. */
void callsound_stop(void)
{
    if (!S.run)
        return;
    S.run = 0;
    pthread_join(S.th, NULL);
    wav_close();
    if (S.fd >= 0)
        close(S.fd);
    libusb_release_interface(S.h, S.iface);
    libusb_close(S.h);
    libusb_exit(S.usb);
}

#else /* Windows, or no libusb */

int callsound_start(const char *port, int volume, const char *listen, const char *wav_dir, char *newport, size_t cap,
                    char *err, size_t errcap)
{
    (void)volume;
    (void)listen;
    (void)wav_dir;
    snprintf(newport, cap, "%s", port);
    snprintf(err, errcap, "not in this build");
    return -1;
}
void callsound_new_call(void) { }
void callsound_stop(void) { }

#endif
