/* SPDX-License-Identifier: MPL-2.0 */
/* fuzz_vmu_import.c - files from the PC into the VMU tab (vmu_import): .DCI,
 * .VMS + .VMI and whole-VMU files (.bin, byte-swapped .dcm). The save folder
 * is read-only, so only the reading is exercised (nothing gets written).
 * Byte 0 picks the kind; whole-VMU input is laid over a valid empty VMU from
 * the FAT down, so the chain walking is reached. */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../src/util/json.h"
#include "../src/services/vmu.h"

static vmu_store st;

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    (void)argc;
    (void)argv;
    mkdir("build/fuzz-vmu-import", 0755);
    chmod("build/fuzz-vmu-import", 0555);
    vmu_init(&st, "build/fuzz-vmu-import");
    return 0;
}

static void swap(uint8_t *d, size_t n)
{
    size_t i;
    for (i = 0; i + 3 < n; i += 4) {
        uint8_t a = d[i], b = d[i + 1];
        d[i] = d[i + 3];
        d[i + 1] = d[i + 2];
        d[i + 2] = b;
        d[i + 3] = a;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t n)
{
    vmu_file f[2];
    size_t nf = 1;
    uint8_t *img = NULL;
    json *r;
    if (!n)
        return 0;
    switch (data[0] % 4) {
    case 0:
        f[0].name = "x.DCI";
        f[0].data = data + 1;
        f[0].len = n - 1;
        break;
    case 1: {
        size_t cut = n > 2 ? data[1] % (n - 1) : 0;
        f[0].name = "X.VMS";
        f[0].data = data + 1;
        f[0].len = cut;
        f[1].name = "x.vmi";
        f[1].data = data + 1 + cut;
        f[1].len = n - 1 - cut;
        nf = 2;
        break;
    }
    default: {
        static const uint16_t info[] = { 255, 0, 255, 254, 1, 253, 13, 0, 200, 31, 0, 128 };
        size_t k, m = n - 1 < 14 * 512 ? n - 1 : 14 * 512;
        img = calloc(1, VMU_IMAGE_SIZE);
        if (!img)
            return 0;
        memset(img + 255 * 512, 0x55, 16);
        for (k = 0; k < 12; k++) {
            img[255 * 512 + 0x40 + 2 * k] = (uint8_t)info[k];
            img[255 * 512 + 0x41 + 2 * k] = (uint8_t)(info[k] >> 8);
        }
        /* input: FAT (block 254) first, then the directory 253 down to 241 */
        memcpy(img + 254 * 512, data + 1, m < 512 ? m : 512);
        if (m > 512)
            memcpy(img + 241 * 512, data + 1 + 512, m - 512);
        if (data[0] % 4 == 3)
            swap(img, VMU_IMAGE_SIZE);
        f[0].name = data[0] % 4 == 3 ? "card.dcm" : "card.bin";
        f[0].data = img;
        f[0].len = VMU_IMAGE_SIZE;
    }
    }
    r = vmu_import(&st, f, nf, "");
    json_free(r);
    free(img);
    return 0;
}
