/* SPDX-License-Identifier: MPL-2.0 */
/* test_modem.c - telling a modem from another serial device (modem_probe_why), on a pseudo-terminal. */
#define _XOPEN_SOURCE 600
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../src/modem/modem.h"
#include "../src/platform/plat.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

typedef struct {
    int fd;
    const char *a, *b;      /* the answer to the first AT, in two pieces */
} device;

static void answer(void *ctx)
{
    device *d = ctx;
    char buf[64];
    if (read(d->fd, buf, sizeof buf) > 0) {
        if (write(d->fd, d->a, strlen(d->a)) < 0)
            return;
        plat_sleep_ms(150);
        if (write(d->fd, d->b, strlen(d->b)) < 0)
            return;
    }
}

static int probe(const char *a, const char *b, char *why, size_t cap)
{
    device d;
    plat_thread *t;
    int r, gone, keep;
    d.fd = posix_openpt(O_RDWR | O_NOCTTY);
    d.a = a;
    d.b = b;
    if (d.fd < 0 || grantpt(d.fd) != 0 || unlockpt(d.fd) != 0)
        return -1;
    keep = open(ptsname(d.fd), O_RDWR | O_NOCTTY);
    t = plat_thread_start(answer, &d);
    r = modem_probe_why(ptsname(d.fd), 1, why, cap, &gone);
    plat_thread_join(t);
    close(keep);
    close(d.fd);
    return r;
}

int main(void)
{
    char why[200];
    CHECK(probe("\r\nOK\r\n", "", why, sizeof why) == 1);
    CHECK(probe("AT\r\r\nO", "K\r\n", why, sizeof why) == 1);     /* echo, and cut in two */
    CHECK(probe("\xff\x01\r\nOK \r\n", "", why, sizeof why) == 1);
    CHECK(probe("\r\nNOT OK\r\n", "", why, sizeof why) == 0 && strstr(why, "not with OK"));
    CHECK(probe("BOOK\r\nOKAY\r\n", "status: OK\r\n", why, sizeof why) == 0);
    CHECK(probe("\r\nERROR\r\n", "", why, sizeof why) == 0);
    printf("test_modem: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
