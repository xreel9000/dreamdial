/* SPDX-License-Identifier: MPL-2.0 */
/* dcnow_site.h - the Dreamcast Now website from the app (dreamdial_gui.py's
 * dcnow_get_profile / dcnow_save_profile / gravatar_check /
 * resolve_dcnow_id): the name and picture a Dreamcast Now ID shows, and
 * finding the ID of a DreamPi on the network.
 *
 * All blocking (network): call from helper threads. Requests go through
 * feeds_request (one at a time; DREAMDIAL_TEST_FEEDS redirects them in
 * tests). Error texts are for the user. */
#ifndef DPC_DCNOW_SITE_H
#define DPC_DCNOW_SITE_H

#include <stddef.h>

#include "../util/json.h"

/* dreamcast.online's configure pages only work over plain http */
#define SITE_DCNOW "http://dreamcast.online"

/* {"username", "email_hash"} the site has for id, or NULL with err */
json *site_get_profile(const char *id, char *err, size_t errcap);
/* Fill in the form dreamcast.online/now/configure/ shows after it detects a
 * DreamPi, directly; then read it back (the site answers 200 even when it
 * keeps nothing). 0 = saved, -1 = err. */
int site_save_profile(const char *id, const char *username, const char *email, int keep_picture, char *err, size_t errcap);
/* Gravatar picture for the email (MD5 of it, trimmed and lowercased):
 * {"registered": true, "image": url} / {"registered": false}, or NULL + err */
json *site_gravatar(const char *email, char *err, size_t errcap);

/* What the user typed -> a Dreamcast Now ID: the ID itself, a MAC address
 * (AA:BB:CC:DD:EE:FF), or a DreamPi's address (asked on port 1998; empty =
 * dreampi.local). src = where it came from, for the page. -1 = err. */
int site_resolve_id(const char *text, char id[65], char *src, size_t srccap, char *err, size_t errcap);
/* DreamPi's ID for a MAC: sha256 of it written as AA:BB:CC:DD:EE:FF. 12 hex
 * digits in mac (other characters ignored). -1 = not 12 digits. */
int site_id_from_mac(const char *mac, char id[65]);

/* helpers, shared with the tests */
char *site_urlencode(const char *s);                 /* quote_plus; malloc'd */
void site_email_hash(const char *email, char out[33]);   /* md5 of trimmed, lowercased */

#endif
