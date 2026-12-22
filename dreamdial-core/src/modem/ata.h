/* SPDX-License-Identifier: MPL-2.0 */
/* ata.h - phone adapter (ATA) helpers for dreamdial-gui: the C port of
 * dreamdial_ata.py (archive/python-app).
 *
 * Calls through an adapter are plain SIP + RTP (sip.c), so any SIP adapter
 * works once it sends its calls to this PC. Only the automatic setup is per
 * model: the Cisco/Linksys "Sipura" family (SPA112/SPA122) is the first
 * profile (parameter names from src/hw/ataprov.py).
 *
 *   find     ask every address of the home network "who are you" (SIP OPTIONS)
 *   report   log in, read the settings + status, compare with what we want
 *   setup    back up, refuse phone-company adapters, send our profile, read back
 *   undo     put back the values DreamDial changes, from the first backup
 *
 * Everything here blocks (network waits of up to ~90 s for setup), so
 * dreamdial-gui runs it on a helper thread. Whatever the adapter sends is
 * untrusted: replies are size-capped and parsed with bounds checks.
 * Safety: an adapter registered with a phone company (or managed remotely by
 * one) is never changed. */
#ifndef DPC_ATA_H
#define DPC_ATA_H

#include <stddef.h>
#include <stdint.h>

#include "../util/json.h"

#define ATA_MAX_PORTS 16
#define ATA_NUM_GAINS 5
#define ATA_NUM_IMPEDANCES 8
extern const int ata_gains[ATA_NUM_GAINS];
extern const char *const ata_impedances[ATA_NUM_IMPEDANCES];

/* What one request needs, copied from the settings by the event loop. */
typedef struct {
    char host[64];          /* "" = none set up */
    char user[64];
    char pass[128];         /* "" = "admin" */
    char profile[16];       /* "spa" = automatic setup */
    int port;               /* phone port 1.. */
    int gain;               /* dB to the Dreamcast */
    char impedance[32];
    char backup_dir[1040];  /* <config>/ata */
    char find_host[64];     /* "find": only this address ("" = whole network) */
} ata_args;

/* One command: "find", "steps", "report", "uptime", "setup", "undo".
 * Always returns an object; problems come back as {"error": text}. */
json *ata_command(const char *cmd, const ata_args *a);

/* ---- the pieces (for tests and the fuzzer) ---- */

/* Sipura flat profile: <Name ua="..">value</Name> -> {name: value}. */
json *ata_parse_flat(const char *text, size_t n);
/* status.xml: <Name ...>value< -> {name: value}. */
json *ata_parse_status(const char *text, size_t n);
/* "3 days and 22:44:37" / "22:44:37" -> seconds, -1 if unknown. */
long ata_parse_uptime(const char *text);
/* Highest Line_Enable_<n>_ (capped at ATA_MAX_PORTS), 0 if none. */
int ata_ports_in(const json *cfg);
/* The settings we want ({name: value}, in profile order). */
json *ata_wanted(int port, const char *server_ip, int gain_db, const char *impedance);
/* Names in want whose value in cfg differs (case-insensitive, numbers as numbers). */
json *ata_check(const json *want, const json *cfg);
/* Why this adapter belongs to a phone company, or 0 (why gets the reason). */
int ata_provider_use(const json *cfg, const char *server_ip, char *why, size_t cap);
/* The login page's password hash (32 hex digits + NUL); "" for no password. */
void ata_login_hash(const char *pw, char out[33]);
/* SIP Server/User-Agent -> "spa" + "Cisco SPA112", or 0. */
int ata_profile_of(const char *agent, char *model, size_t cap);
/* The profile XML we hand the adapter (malloc'd). */
char *ata_profile_xml(const json *params);

#endif
