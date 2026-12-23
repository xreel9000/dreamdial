/* SPDX-License-Identifier: MPL-2.0 */
/* ata_int.h - shared between ata.c (finding adapters, the Cisco/Linksys
 * profile, the commands) and ata_gs.c (the Grandstream profile). */
#ifndef DPC_ATA_INT_H
#define DPC_ATA_INT_H

#include "ata.h"

#define ATA_MAX_REPLY (1u << 20)    /* an adapter's whole settings file is ~60 KB */

/* NET = couldn't talk to it (shown as "Can't reach the adapter at ..."),
 * MSG = something to show as is. */
enum { E_OK, E_NET, E_MSG };
typedef struct {
    int kind;
    char text[300];
} err_t;

/* Fills e; always -1. msg may hold one "%s", replaced by arg (done by hand:
 * msg is never a printf format). */
int ata_fail(err_t *e, int kind, const char *msg, const char *arg);
/* The device's network card address, once the PC has talked to it. 0 / -1. */
int ata_card(uint32_t ip, uint8_t mac[6]);
int ata_parse_ip(const char *s, uint32_t *ip);
/* key=value, URL-encoded, with a & in between. */
void ata_form_add(jbuf *b, const char *key, const char *v);
/* A port number from the environment (tests), else dflt. */
uint16_t ata_test_port(const char *env, uint16_t dflt);
/* Saves text as <dir>/<mac>-last.xml, and as <mac>-original.xml if there is
 * none yet (the Undo target). 0, or -1 with e. */
int ata_backup(const char *dir, const char *mac, const char *text, err_t *e);
/* The first backup's text (free it), NULL with e if there is none. */
char *ata_backup_read(const char *dir, const char *mac, size_t *n, err_t *e);
/* {"total", "bad", "uptime_before"} (takes bad). */
json *ata_result(const json *params, json *bad, long uptime_before);

/* The impedance as this Cisco spells it (mpp = ATA 191/192). */
const char *ata_spa_impedance(const char *imp, int mpp);
/* The impedance as Grandstream's "SLIC Setting" names it. */
const char *ata_gs_line_name(const char *impedance);

/* ---- Grandstream HT801 V2 / HT802 V2 (ata_gs.c) ---- */

typedef struct {
    const char *host, *user, *pass;
    int tls;                    /* its web page: 0 = http, 1 = https */
    int factory_password;
    char cookie[1024], token[80];
} gs_t;

json *gs_report(gs_t *g, int port, const char *me, int gain, const char *imp, err_t *e);
json *gs_setup(gs_t *g, int port, const char *me, int gain, const char *imp, const char *dir, err_t *e);
json *gs_undo(gs_t *g, const char *me, const char *dir, err_t *e);
/* Does its web page answer? (No login: this is asked every few seconds.) */
int gs_answers(gs_t *g);
/* A device at ip with a Grandstream network card: model gets a name. 1 = its
 * web page is the kind we can set up, 0 = the older kind, -1 = not Grandstream. */
int gs_probe(const char *host, char *model, size_t cap);

#endif
