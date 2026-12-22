/* SPDX-License-Identifier: MPL-2.0 */
/* fuzz_vmu.c - libFuzzer: whole HTTP requests into the VMU page (vmu_http),
 * plus the save parsers (icon GIF from arbitrary VMS bytes, upload decoding).
 * The save folder is build/fuzz-vmu, made read-only by `make fuzz-vmu-run`
 * so uploads fail to write instead of filling the disk. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../src/app/log.h"
#include "../src/services/vmu.h"

static void quiet(void *ctx, int level, const char *msg) { (void)ctx; (void)level; (void)msg; }

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t n);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t n)
{
    static vmu_store st;
    static int init;
    uint8_t *reply = NULL;
    size_t rl = 0, gl = 0;
    vmu_save sv;
    char err[160];
    uint8_t *g;
    if (!init) {
        dpc_log_set_sink(quiet, NULL);
        vmu_init(&st, "build/fuzz-vmu");
        init = 1;
    }
    if (n && data[0] == 'V') {          /* VMS bytes -> icon (data, game, ICONDATA_VMS) */
        g = vmu_icon_gif(data + 1, n - 1, 0, "X", 2, -1, &gl);
        free(g);
        g = vmu_icon_gif(data + 1, n - 1, 1, "X", 1, 0xF0FFFF, &gl);
        free(g);
        g = vmu_icon_gif(data + 1, n - 1, 0, "ICONDATA_VMS", 3, -1, &gl);
        free(g);
        return 0;
    }
    if (n && data[0] == 'U') {
        if (vmu_decode_upload(data + 1, n - 1, &sv, err, sizeof err) == 0)
            free(sv.vms);
        return 0;
    }
    if (vmu_http(&st, data, n, 0, &reply, &rl) == 1)
        free(reply);
    reply = NULL;
    if (vmu_http(&st, data, n, 1, &reply, &rl) == 1)
        free(reply);
    return 0;
}
