/* SPDX-License-Identifier: MPL-2.0 */
/* ata.h - phone adapter (ATA) helpers for dreamdial-gui: the C port of
 * dreamdial_ata.py (archive/python-app).
 *
 * Calls through an adapter are plain SIP + RTP (sip.c), so any SIP adapter
 * works once it sends its calls to this PC. Only the automatic setup is per
 * model: the Cisco/Linksys "Sipura" family (SPA112/SPA122; parameter names
 * from src/hw/ataprov.py; ATA 191/192 with multiplatform firmware) and the Grandstream HT801 V2 / HT802 V2 (ata_gs.c).
 *
 *   find     ask every address of the home network "who are you" (SIP OPTIONS)
 *   report   log in, read the settings + status, compare with what we want
 *   setup    back up, refuse phone-company adapters, send our profile, read back
 *   undo     put back the values DreamDial changes, from the first backup
 *
 * Everything here blocks (network waits of up to ~2.5 min for setup), so
 * dreamdial-gui runs it on a helper thread. Whatever the adapter sends is
 * untrusted: replies are size-capped and parsed with bounds checks.
 * Safety: an adapter registered with a phone company (or managed remotely by
 * one) is never changed. */
#ifndef DPC_ATA_H
#define DPC_ATA_H

#include <stddef.h>
#include <stdint.h>

#include "../net/https.h"
#include "../util/json.h"

#define ATA_MAX_PORTS 16
#define ATA_NUM_GAINS 5
#define ATA_NUM_LEVELS 5
#define ATA_LEVEL_DEFAULT (-8)
#define ATA_NUM_IMPEDANCES 8
extern const int ata_gains[ATA_NUM_GAINS];
/* The loudest V.90 download signal the Dreamcast may ask for, dBm0 (0 = the standard -4.5). Louder codes
 * overflow inside an SPA112, before its volume setting, so turning that down doesn't help. */
extern const int ata_levels[ATA_NUM_LEVELS];
extern const char *const ata_impedances[ATA_NUM_IMPEDANCES];

/* What one request needs, copied from the settings by the event loop. */
typedef struct {
    char host[64];          /* "" = none set up */
    char user[64];
    char pass[128];         /* "" = "admin" */
    char profile[16];       /* "spa" / "gs" / "obi" = automatic setup */
    char model[64];         /* as found (picks the written steps) */
    int port;               /* phone port 1.. */
    int gain;               /* dB to the Dreamcast */
    char impedance[32];
    char backup_dir[1040];  /* <config>/ata */
    char find_host[64];     /* "find": only this address ("" = whole network) */
} ata_args;

/* One command: "find", "steps", "report", "uptime", "setup", "undo"; "lanside"
 * (is this PC on an OBi202's LAN jack?) and "unlock" (from there).
 * Always returns an object; problems come back as {"error": text}. */
json *ata_command(const char *cmd, const ata_args *a);

/* One HTTPS request to a device on the home network (feeds_lan_request in the
 * app): the HTTP status and *text, or -1 with err. NULL = no HTTPS, so no
 * Grandstream setup (tests of the parsers don't link mbedTLS). */
extern int (*ata_https)(const https_opts *o, char **text, char *err, size_t errcap);

/* ---- the pieces (for tests and the fuzzer) ---- */

/* Sipura flat profile: <Name ua="..">value</Name> -> {name: value}. */
json *ata_parse_flat(const char *text, size_t n);
/* The web page of a PAP2T / SPA2102 / SPA3102: "Label:" + its box or list ->
 * {name: value}, named as in a flat profile (ata_sipura.c). */
json *ata_parse_web(const char *html, size_t n);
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
/* SIP Server/User-Agent -> "spa" + "Cisco SPA112" / "Cisco ATA 191", or 0. */
int ata_profile_of(const char *agent, char *model, size_t cap);
/* Grandstream: SIP User-Agent -> "Grandstream HT802V2" and its number of ports
 * if we can set it up, 0 = a Grandstream we can't, -1 = something else. */
int ata_gs_model_of(const char *agent, char *model, size_t cap);
/* The settings we want ({"P47": value, ...}). cfg (may be NULL) = what the
 * adapter has: extras it doesn't know are left out. NULL if it lacks one we
 * can't do without. profiles = an HT81x V2 (the port gets the profile of the same number). */
json *ata_gs_wanted(int port, int profiles, const char *server_ip, int gain_db, const char *impedance, const json *cfg);
/* "P47" -> "SIP server" (the P number itself if unknown). */
const char *ata_gs_label(const char *key);
int ata_gs_provider_use(const json *cfg, const char *server_ip, char *why, size_t cap);
/* "21:06:47 up 22 days, 3:04" -> seconds, -1 if unknown. */
long ata_gs_uptime(const char *text);
/* Obihai: as ata_gs_model_of. */
int ata_obi_model_of(const char *agent, char *model, size_t cap);
/* One of its XML pages into cfg (see ata_obi.c). How many settings, -1 = no memory. */
int ata_obi_parse(json *cfg, const char *page, const char *s, size_t n);
/* {"PAGE/Name": value}. NULL + *missing: a setting it should have and doesn't. */
json *ata_obi_wanted(int port, const char *server_ip, int gain_db, const char *impedance, const json *cfg,
                     const char **missing);
int ata_obi_provider_use(const json *cfg, const char *server_ip, char *why, size_t cap);
/* " 2 Days 17:07:14    (4)" -> seconds, -1 if unknown. */
long ata_obi_uptime(const char *text);
/* Setting it up by hand: [{title, text, set: [{name, value, why}]}], with the
 * names this model's web page uses (ata_guide.c). */
json *ata_guide(const char *model, int port, const char *me, int gain_db, const char *impedance);
/* The profile XML we hand the adapter (malloc'd). */
char *ata_profile_xml(const json *params);

#endif
