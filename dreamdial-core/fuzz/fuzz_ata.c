/* SPDX-License-Identifier: MPL-2.0 */
/* fuzz_ata.c - libFuzzer: anything a phone adapter could send (its settings
 * and status pages or web page, a login challenge, a SIP Server header, an uptime text) into the parsers.
 * What the flat-profile reader accepts must write out as our profile XML and
 * read back to the same values. No network: only the parsers are called. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../src/modem/ata_int.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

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
    (void)ata_gs_model_of(z, model, sizeof model);
    (void)ata_gs_uptime(z);
    (void)ata_gs_provider_use(s, "10.0.0.5", why, sizeof why);
    json_free(ata_gs_wanted(2, size & 1, "10.0.0.5", -6, "600", s));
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
    json_free(ata_parse_web(t, size));
    {   /* an OBi's pages */
        const char *missing;
        json *o = json_new(JSON_OBJ);
        if (!o || ata_obi_parse(o, "VS_1_CODEC_1_", t, size) < 0)
            abort();
        json_free(ata_obi_wanted(1, "10.0.0.5", -6, "600", o, &missing));
        (void)ata_obi_provider_use(o, "10.0.0.5", why, sizeof why);
        (void)ata_obi_model_of(z, model, sizeof model);
        (void)ata_obi_uptime(z);
        json_free(o);
    }
    {   /* a login question */
        char auth[1024];
        (void)ata_web_auth(z, "admin", "x", "GET", "/", auth, sizeof auth);
    }
    free(z);
    return 0;
}
