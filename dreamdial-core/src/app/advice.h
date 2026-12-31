/* SPDX-License-Identifier: MPL-2.0 */
/* advice.h - what to tell the user when the modem can't be used: one place for
 * the wording (docs/error-messages-mockup.html), shared by the modem, Apple modem
 * and phone adapter paths. Each one logs the problem (ERROR), the fix ("-> " lines)
 * and the details, and returns the display text: "Title: what to do". */
#ifndef DPC_ADVICE_H
#define DPC_ADVICE_H

#include <stddef.h>

/* The modem port wouldn't open. why = PLAT_OPEN_*; err = the system's reason. */
const char *advice_modem_open(const char *port, const char *err, int why);
/* The modem stopped answering mid-run, and opening it again failed. */
const char *advice_modem_lost(const char *port, const char *err);
/* No modem anywhere. */
const char *advice_no_modem(void);
/* Linux: the port exists but this user may not open it. vid/pid 0 = unknown. */
const char *advice_no_permission(const char *port, unsigned vid, unsigned pid);
/* The Apple USB Modem couldn't be opened; present = seen on USB,
 * denied = this user may not use its USB device (Linux). */
const char *advice_apple_open(int present, int denied, const char *err);
/* The Apple USB Modem stopped sending sound. */
const char *advice_apple_lost(int usb_gone);

#endif
