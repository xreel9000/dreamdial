/* fuzz_ata.c - libFuzzer: anything a phone adapter could send (its settings
 * and status pages, a SIP Server header, an uptime text) into the parsers.
 * What the flat-profile reader accepts must write out as our profile XML and
 * read back to the same values. No network: only the parsers are called. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../src/modem/ata.h"
#include "../src/gui/gui.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

char *gui_read_file(const char *path, size_t cap, size_t *len) { (void)path, (void)cap, (void)len; return NULL; }
int gui_write_file(const char *path, const char *d, size_t len, int p) { (void)path, (void)d, (void)len, (void)p; return -1; }

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    const char *t = (const char *)data;
    json *f = ata_parse_flat(t, size), *s = ata_parse_status(t, size), *w, *bad, *back;
    char *z = malloc(size + 1), model[64], why[300], h[33], *xml;
    size_t k;
    if (!f || !s || !z)
        abort();
    memcpy(z, data, size);
    z[size] = 0;
    (void)ata_parse_uptime(z);
    (void)ata_profile_of(z, model, sizeof model);
    ata_login_hash(z, h);
    (void)ata_ports_in(f);
    (void)ata_provider_use(f, "10.0.0.5", why, sizeof why);
    w = ata_wanted(1, "10.0.0.5", -6, "600");
    bad = ata_check(w, f);
    if (!w || !bad)
        abort();
    /* values without a NUL survive our XML and come back the same */
    xml = ata_profile_xml(f);
    if (!xml)
        abort();
    back = ata_parse_flat(xml, strlen(xml));
    if (!back)
        abort();
    for (k = 0; k < f->len; k++)
        if (!memchr(f->items[k].str, 0, strlen(f->items[k].str)) &&
            strcmp(json_get_str(back, f->keys[k], "\x01"), f->items[k].str) != 0 &&
            strlen(f->items[k].str) == f->items[k].len)
            abort();
    json_free(back);
    free(xml);
    json_free(bad);
    json_free(w);
    json_free(f);
    json_free(s);
    free(z);
    return 0;
}
