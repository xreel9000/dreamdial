/* SPDX-License-Identifier: MPL-2.0 */
/* Exercise the actual event-thread logic with no USB device or bus access. */
#define _GNU_SOURCE
#include <assert.h>
#include <libusb-1.0/libusb.h>

static int submissions, submit_error;
static int fake_submit(struct libusb_transfer *t)
{
    assert(t->type == LIBUSB_TRANSFER_TYPE_CONTROL);
    ++submissions;
    return submit_error;
}
#define libusb_submit_transfer fake_submit
#include "../src/modem/rtline.c"
#undef libusb_submit_transfer

static void complete(enum libusb_transfer_status status, int n)
{
    lc.transfer->status = status;
    lc.transfer->actual_length = n;
    lc.transfer->callback(lc.transfer);
}

static void test_poll(void)
{
    lc.transfer = libusb_alloc_transfer(0);
    assert(lc.transfer);
    g_lc_ms = 200;
    g_resp_ready = 1;  /* stale notification from startup */
    lc_step(now_s());
    assert(lc.phase == LC_SEND && !g_resp_ready && submissions == 1);
    const unsigned char send[] = {0x21, 0, 0, 0, 1, 0, 3, 0, 0x80, 12, 0};
    assert(!memcmp(lc.buf, send, sizeof send));
    g_resp_ready = 1;  /* notification beats the SEND completion */
    lc_step(now_s());
    assert(submissions == 1);
    complete(LIBUSB_TRANSFER_COMPLETED, 3);
    lc_step(now_s());
    const unsigned char get[] = {0xa1, 1, 0, 0, 1, 0, 2, 0};
    assert(!memcmp(lc.buf, get, sizeof get));
    assert(lc.phase == LC_GET && submissions == 2);
    libusb_control_transfer_get_data(lc.transfer)[0] = 0x44;
    complete(LIBUSB_TRANSFER_COMPLETED, 2);
    assert(lc.phase == LC_IDLE && g_lc_val == 4 && g_lc_seq == 1);
    lc_step(lc.due - 0.001);
    assert(submissions == 2);

    /* Missing notification: wait without submitting anything until the
     * deadline. A short response must not count as an on-hook reading. */
    lc_step(lc.due);
    complete(LIBUSB_TRANSFER_COMPLETED, 3);
    lc_step(lc.due - 0.001);
    assert(lc.phase == LC_WAIT && submissions == 3);
    lc_step(lc.due);
    assert(lc.phase == LC_GET && submissions == 4);
    complete(LIBUSB_TRANSFER_COMPLETED, 0);
    assert(lc.phase == LC_IDLE && g_lc_val == 4 && g_lc_seq == 1);
    submit_error = LIBUSB_ERROR_IO;
    lc_step(lc.due);
    assert(lc.phase == LC_IDLE && !g_polling && submissions == 5);
    submit_error = 0;
    lc_step(lc.due);
    complete(LIBUSB_TRANSFER_TIMED_OUT, 0);
    assert(lc.phase == LC_IDLE && !g_polling && submissions == 6);
    lc_step(lc.due);
    complete(LIBUSB_TRANSFER_COMPLETED, 3);
    g_lc_quit = 1;
    g_resp_ready = 1;
    lc_step(now_s());
    assert(lc.phase == LC_GET && submissions == 8);
    libusb_control_transfer_get_data(lc.transfer)[0] = 0x40;
    complete(LIBUSB_TRANSFER_COMPLETED, 2);
    lc_step(lc.due);
    assert(lc.phase == LC_IDLE && submissions == 8 && g_lc_val == 0 && g_lc_seq == 2);
    libusb_free_transfer(lc.transfer);
    lc.transfer = NULL;
}

static void test_log(void)
{
    /* Simulate a blocked disk by holding the stream lock. USB must be
     * able to fill the pipe, drop excess messages and keep running. */
    FILE *f = tmpfile();
    assert(f);
    g_amlog = f;
    flockfile(f);
    start_log();
    assert(g_logpipe[1] >= 0 && (fcntl(g_logpipe[1], F_GETFL) & O_NONBLOCK));
    g_on_ev = 1;
    for (int i = 0; i < 100000 && !g_log_lost; i++) usb_log("lc %d fdt 1\n", i);
    assert(g_log_lost == 1);
    funlockfile(f);
    g_on_ev = 0;
    stop_log();
    rewind(f);
    char line[128];
    assert(fgets(line, sizeof line, f) && !strcmp(line, "lc 0 fdt 1\n"));
    fclose(f);
    g_amlog = NULL;
}

int main(void)
{
    g_amlog = tmpfile();
    assert(g_amlog);
    test_poll();
    fclose(g_amlog);
    g_amlog = NULL;
    test_log();
    puts("test_apple_usb: OK");
    return 0;
}
