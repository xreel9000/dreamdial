/* SPDX-License-Identifier: MPL-2.0 */
/* fuzz_feeds.c - the web feed parsers (src/services/feeds.c): the Dreamcast Live
 * calendar, event descriptions, the Dreamcast Now page and the Sylverant
 * status page. Byte 0 picks the parser; the rest is the text, as raw bytes
 * from the network (decoded the way the app does). Nothing is fetched. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../src/services/feeds.h"
#include "../src/util/json.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char *t, err[200];
    json *r = NULL;
    if (size < 1)
        return 0;
    t = feeds_utf8((const char *)data + 1, size - 1);
    if (!t)
        return 0;
    switch (data[0] % 7) {
    case 0:     /* a two-month window round now */
        r = feeds_parse_events(t, 1788000000, 1788000000 + 62 * 86400, err, sizeof err);
        break;
    case 1:     /* a longer window (the app caps it at 62 days) */
        r = feeds_parse_events(t, 1788000000 - 400 * 86400, 1788000000 + 400 * 86400, err, sizeof err);
        break;
    case 2:
        r = feeds_clean_about(t);
        break;
    case 3:
        r = feeds_page_cards(t, data[0] & 8 ? "online" : "offline");
        json_free(r);
        r = feeds_dcnow_names(t);
        json_free(r);
        r = feeds_page_players(t);
        break;
    case 4:
        r = feeds_sylverant(t);
        break;
    case 5: {   /* GitHub's list of releases */
        json *list = json_parse(t, strlen(t), NULL, 0);
        r = feeds_newest_release(list);
        json_free(list);
        free(feeds_release_note(t));
        feeds_version_cmp(t, "0.1");
        break;
    }
    default: {
        int64_t v;
        free(feeds_unescape(t, strlen(t)));
        free(feeds_norm(t));
        feeds_parse_iso(t, &v);
        break;
    }
    }
    json_free(r);
    free(t);
    return 0;
}
