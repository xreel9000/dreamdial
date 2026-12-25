/* SPDX-License-Identifier: MPL-2.0 */
/* test_vmu.c - the VMU page (src/services/vmu*.c).
 *
 *   test_vmu                 unit checks in a scratch folder (build/vmu-test)
 *   test_vmu gif DIR STEM SCALE BG   icon GIF to stdout   } used by
 *   test_vmu page DIR                the page to stdout   } tests/vmu_crosscheck.py
 *   test_vmu get DIR TARGET          a whole HTTP reply   } against dreamdial_vmu.py
 *   test_vmu post DIR TARGET CTYPE BODYFILE   a whole HTTP reply to a POST
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../src/app/log.h"
#include "../src/platform/plat.h"
#include "../src/services/vmu.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static const char DC_B64[] = "AZOLYNdnETmP6ci3Sze9IyXBhDgfQq7l5batM4rpKJj8CusxRF+k2V0wUGo1vWH/";
static char last_change[128];

static void on_change(void *ctx, const char *what)
{
    (void)ctx;
    snprintf(last_change, sizeof last_change, "%s", what);
}

/* empty the scratch folder (works on Windows too, no shell) */
static const char *wipe_dir;
static void wipe_one(void *ctx, const char *name)
{
    char p[600];
    (void)ctx;
    snprintf(p, sizeof p, "%s/%s", wipe_dir, name);
    remove(p);
}

static void wipe(const char *dir)
{
    wipe_dir = dir;
    plat_list_dir(dir, wipe_one, NULL);
}

static void quiet(void *ctx, int level, const char *msg)
{
    (void)ctx; (void)level; (void)msg;
}

/* the Dreamcast browser's base64 (shuffled alphabet), with line breaks */
static size_t dc_b64(const uint8_t *d, size_t n, char *out)
{
    size_t i, k = 0;
    for (i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)d[i] << 16 | (i + 1 < n ? (uint32_t)d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        out[k++] = DC_B64[v >> 18 & 63];
        out[k++] = DC_B64[v >> 12 & 63];
        out[k++] = i + 1 < n ? DC_B64[v >> 6 & 63] : '=';
        out[k++] = i + 2 < n ? DC_B64[v & 63] : '=';
        if (i % 57 == 54)
            out[k++] = '\n';
    }
    out[k] = 0;
    return k;
}

/* a data save: header with descriptions, one icon frame */
static void make_vms(uint8_t *v, size_t n)
{
    size_t i;
    memset(v, 0, n);
    memcpy(v, "TEST SAVE       ", 16);
    memcpy(v + 16, "A long description & <tags>     ", 32);
    memcpy(v + 48, "dreamdial-core    ", 16);
    v[0x40] = 1;                                  /* one icon frame */
    v[0x60] = 0x00; v[0x61] = 0x00;               /* colour 0: transparent */
    v[0x62] = 0x00; v[0x63] = 0xFF;               /* colour 1: opaque red */
    for (i = 0; i < 512; i++)
        v[0x80 + i] = (uint8_t)(i % 3 ? 0x11 : 0x10);
    for (i = 0x80 + 512; i < n; i++)
        v[i] = (uint8_t)(i * 7);
}

static int http(vmu_store *st, const char *req, size_t n, char **out, size_t *outlen)
{
    uint8_t *r = NULL;
    int k = vmu_http(st, (const uint8_t *)req, n, 0, &r, outlen);
    if (k == 1 && r) {          /* an end mark, for strstr */
        uint8_t *z = realloc(r, *outlen + 1);
        if (z) {
            z[*outlen] = 0;
            r = z;
        }
    }
    *out = (char *)r;
    return k;
}

/* a VMU as an older version left it: folder and name on their own, one save in it */
static void old_vmu(const char *dir, const char *id, const char *name)
{
    char p[600];
    FILE *f;
    snprintf(p, sizeof p, "%s/%s", dir, id);
    plat_mkdirs(p);
    snprintf(p, sizeof p, "%s/%s/vmu.json", dir, id);
    if ((f = fopen(p, "wb")) != NULL) {
        fprintf(f, "{\"name\": \"%s\", \"colour\": \"red\", \"size\": 200}", name);
        fclose(f);
    }
    snprintf(p, sizeof p, "%s/%s/KEEP.TXT", dir, id);
    if ((f = fopen(p, "wb")) != NULL) {
        fputs(name, f);
        fclose(f);
    }
}

static int holds(const char *dir, const char *id, const char *name)
{
    char p[600], got[64] = "";
    FILE *f;
    snprintf(p, sizeof p, "%s/%s/KEEP.TXT", dir, id);
    if (!(f = fopen(p, "rb")))
        return 0;
    if (!fgets(got, sizeof got, f))
        got[0] = 0;
    fclose(f);
    return !strcmp(got, name);
}

static void folders_follow_names(void)
{
    static const char D[] = "build/vmu-test/names";
    static const char *const IDS[] = {"VMU-10", "VMU-10-2", "Pomni", "Pomni-2", "Shenmue-usa", "VMU-3", "Hand-made"};
    char p[600];
    vmu_store st;
    size_t i;
    for (i = 0; i < sizeof IDS / sizeof IDS[0]; i++) {
        snprintf(p, sizeof p, "%s/%s", D, IDS[i]);
        wipe(p);
        plat_rmdir(p);
    }
    wipe(D);
    vmu_init(&st, D);
    CHECK(vmu_name_folders(&st) == 0);              /* no VMUs yet */
    old_vmu(D, "VMU-10", "Shenmue usa");
    old_vmu(D, "VMU-10-2", "VMU 10");
    old_vmu(D, "Pomni", "Pomni");
    old_vmu(D, "Pomni-2", "Pomni");
    old_vmu(D, "VMU-3", "VMU 3");
    CHECK(vmu_name_folders(&st) == 2);
    CHECK(holds(D, "Shenmue-usa", "Shenmue usa") && holds(D, "VMU-10", "VMU 10"));
    CHECK(holds(D, "Pomni", "Pomni") && holds(D, "Pomni-2", "Pomni") && holds(D, "VMU-3", "VMU 3"));
    CHECK(!vmu_exists(&st, "VMU-10-2"));
    old_vmu(D, "Hand-made", "Something else");      /* once only: a folder renamed by hand later stays */
    CHECK(vmu_name_folders(&st) == 0 && holds(D, "Hand-made", "Something else"));
}

static void put(const char *dir, const char *name, const void *d, size_t n)
{
    char p[600];
    FILE *f;
    snprintf(p, sizeof p, "%s/%s", dir, name);
    if ((f = fopen(p, "wb")) != NULL) {
        fwrite(d, 1, n, f);
        fclose(f);
    }
}

static int there(const char *dir, const char *name)
{
    char p[600];
    struct stat s;
    snprintf(p, sizeof p, "%s/%s", dir, name);
    return stat(p, &s) == 0;
}

static int unreadable(vmu_store *st)
{
    json *o = vmu_overview(st);
    const json *u = json_get(o, "unreadable");
    int n = u ? (int)u->len : 0;
    json_free(o);
    return n;
}

/* a save that can't be read is said, and never quietly left out or left behind */
static void nothing_lost(uint8_t *vms)
{
    static const char D[] = "build/vmu-test/whole";
    static uint8_t dci[32 + 512];
    char id[40], dir[600], stem[40], fname[64], err[200];
    vmu_store st;
    vmu_save sv;
    vmu_file file;
    uint8_t *img;
    size_t len;
    json *r;
    snprintf(dir, sizeof dir, "%s/Main", D);
    wipe(dir);
    plat_rmdir(dir);
    wipe(D);
    vmu_init(&st, D);
    CHECK(vmu_create(&st, "Main", "blue", id, sizeof id) == 0 && !strcmp(id, "Main"));
    memset(&sv, 0, sizeof sv);
    sv.vms = vms;
    sv.len = 512;
    strcpy(sv.vmu_name, "FIRST");
    sv.when.year = 2026;
    sv.when.month = sv.when.day = 1;
    CHECK(vmu_add(&st, &sv, stem, sizeof stem) == 0);
    r = vmu_transfer(&st, stem, "Main", "move", 0);
    CHECK(json_get(r, "id") != NULL);
    json_free(r);
    CHECK(unreadable(&st) == 0);
    img = vmu_export_image(&st, "Main", fname, sizeof fname, err, sizeof err);
    CHECK(img != NULL);
    free(img);

    put(dir, "ALONE.VMS", vms, 512);            /* its .VMI is missing */
    CHECK(unreadable(&st) == 1);
    err[0] = 0;
    img = vmu_export_image(&st, "Main", fname, sizeof fname, err, sizeof err);
    CHECK(!img && strstr(err, "ALONE"));
    free(img);
    err[0] = 0;
    CHECK(vmu_remove(&st, "Main", err, sizeof err) != 0 && strstr(err, "ALONE"));
    CHECK(vmu_exists(&st, "Main") && there(dir, "vmu.json") && there(dir, "FIRST.VMS") && there(dir, "FIRST.VMI") &&
          there(dir, "ALONE.VMS"));

    snprintf(dir, sizeof dir, "%s/Main/ALONE.VMS", D);
    remove(dir);
    CHECK(vmu_remove(&st, "Main", err, sizeof err) == 0 && !vmu_exists(&st, "Main"));
    CHECK(there(D, "FIRST.VMS") && there(D, "FIRST.VMI") && unreadable(&st) == 0);

    /* both files or neither (a folder in the .VMS's place can't be deleted as a file) */
    snprintf(dir, sizeof dir, "%s/FIRST.VMS", D);
    remove(dir);
    plat_mkdirs(dir);
    put(dir, "X", "x", 1);
    CHECK(vmu_delete(&st, "FIRST") == 0 && there(D, "FIRST.VMI") && !there(D, "FIRST.VMI.del"));
    wipe(dir);
    plat_rmdir(dir);
    put(D, "FIRST.VMS", vms, 512);
    CHECK(vmu_delete(&st, "FIRST") == 1 && !there(D, "FIRST.VMI") && !there(D, "FIRST.VMS"));
    CHECK(vmu_delete(&st, "FIRST") == 0);

    memset(dci, 0, sizeof dci);                 /* says 4 blocks, holds 1 */
    dci[0] = 0x33;
    memcpy(dci + 4, "SHORT", 5);
    dci[24] = 4;
    file.name = "SHORT.DCI";
    file.data = dci;
    len = file.len = sizeof dci;
    r = vmu_import(&st, &file, 1, "");
    CHECK(json_get(r, "added")->len == 0 && json_get(r, "errors")->len == 1);
    json_free(r);
    dci[24] = 1;
    r = vmu_import(&st, &file, 1, "");
    CHECK(json_get(r, "added")->len == 1 && json_get(r, "errors")->len == 0);
    json_free(r);
    (void)len;

    {   /* a .VMS cut short on the way: refused, and one that's in the folder is said to be unreadable */
        static uint8_t two[1024];
        char vmi_path[600];
        vmu_file pair[2];
        uint8_t *vmi = NULL;
        size_t vmi_len = 0, n0;
        const char *mime, *got;
        char out_name[80];
        make_vms(two, sizeof two);
        pair[0].name = "PAIR.VMS";
        pair[0].data = two;
        pair[0].len = sizeof two;
        r = vmu_import(&st, pair, 1, "");
        CHECK(json_get(r, "added")->len == 1);
        got = json_get(r, "added")->items[0].str;
        vmi = vmu_export(&st, got, "vmi", out_name, sizeof out_name, &mime, &vmi_len);
        snprintf(vmi_path, sizeof vmi_path, "%s/%s.VMS", D, got);
        CHECK(vmi && vmi_len == 108 && vmi[104] == 0 && vmi[105] == 4);
        pair[1].name = "PAIR.VMI";
        pair[1].data = vmi;
        pair[1].len = vmi_len;
        json_free(r);
        r = vmu_import(&st, pair, 2, "");           /* whole */
        CHECK(json_get(r, "added")->len == 1 && json_get(r, "errors")->len == 0);
        json_free(r);
        n0 = (size_t)unreadable(&st);
        pair[0].len = 512;
        r = vmu_import(&st, pair, 2, "");           /* half of it */
        CHECK(json_get(r, "added")->len == 0 && json_get(r, "errors")->len == 1 &&
              strstr(json_get(r, "errors")->items[0].str, "512 of 1024"));
        json_free(r);
        CHECK((size_t)unreadable(&st) == n0);
        CHECK(plat_file_mtime(vmi_path) >= 0);
        {
            FILE *f = fopen(vmi_path, "wb");
            CHECK(f && fwrite(two, 1, 512, f) == 512);
            if (f)
                fclose(f);
        }
        CHECK((size_t)unreadable(&st) == n0 + 1);
        free(vmi);
    }
    wipe(D);
}

static int unit(void)
{
    static uint8_t vms[1024];
    static char b64[4096], body[8192], req[12000];
    char err[160], stem[40], path[600], *rep;
    size_t rl;
    vmu_store st;
    vmu_save sv;
    FILE *f;
    int k;

    wipe("build/vmu-test/nested/vmu");
    vmu_init(&st, "build/vmu-test/nested/vmu");
    st.on_change = on_change;
    folders_follow_names();
    make_vms(vms, sizeof vms);
    nothing_lost(vms);

    /* empty folder (not even made yet): page says so */
    CHECK(http(&st, "GET / HTTP/1.0\r\n\r\n", 18, &rep, &rl) == 1);
    CHECK(strstr(rep, "HTTP/1.0 200 OK\r\n") == rep && strstr(rep, "No saves yet") && strstr(rep, "Saves kept on your PC: 0 saves."));
    free(rep);
    /* the page's pictures follow the VMU style, each style at its own address */
    {
        static const char *const get[] = {"GET /pic/red.gif HTTP/1.0\r\n\r\n", "GET /pic/2d/red.gif HTTP/1.0\r\n\r\n",
                                          "GET /pic/unsorted.gif HTTP/1.0\r\n\r\n"};
        static const char *const bad[] = {"GET /pic/2d/.gif HTTP/1.0\r\n\r\n", "GET /pic/2d/nope.gif HTTP/1.0\r\n\r\n",
                                          "GET /pic/.gif HTTP/1.0\r\n\r\n", "GET /pic/2d/../red.gif HTTP/1.0\r\n\r\n",
                                          "GET /pic/2d/aaaaaaaaaaaaaaaaaaaaaaaaaaa.gif HTTP/1.0\r\n\r\n"};
        size_t len[3];
        const char *whole = "GET /whole HTTP/1.0\r\n\r\n";
        for (k = 0; k < 3; k++) {
            CHECK(http(&st, get[k], strlen(get[k]), &rep, &len[k]) == 1);
            CHECK(!strncmp(rep, "HTTP/1.0 200", 12) && strstr(rep, "\r\n\r\nGIF8"));
            free(rep);
        }
        CHECK(len[1] < len[0]);
        for (k = 0; k < 5; k++) {
            CHECK(http(&st, bad[k], strlen(bad[k]), &rep, &rl) == 1);
            CHECK(!strstr(rep, "\r\n\r\nGIF8"));
            free(rep);
        }
        CHECK(http(&st, whole, strlen(whole), &rep, &rl) == 1);
        CHECK(strstr(rep, "'/pic/crystal.gif'") && strstr(rep, ">Smoke<") && !strstr(rep, "/pic/2d/"));
        free(rep);
        plat_set_vmu_2d(1);
        CHECK(http(&st, whole, strlen(whole), &rep, &rl) == 1);
        CHECK(strstr(rep, "'/pic/2d/crystal.gif'") && strstr(rep, ">Orange<") && strstr(rep, ">Purple<") &&
              !strstr(rep, ">Smoke<"));
        free(rep);
        plat_set_vmu_2d(0);
        /* the app's colour: the logo and the picked colour */
        CHECK(http(&st, "GET / HTTP/1.0\r\n\r\n", 18, &rep, &rl) == 1);
        CHECK(strstr(rep, "Dream<font color='#f0661c'>Dial</font>") && !strstr(rep, "#2f6fd0"));
        free(rep);
        plat_set_vmu_blue(1);
        CHECK(http(&st, "GET / HTTP/1.0\r\n\r\n", 18, &rep, &rl) == 1);
        CHECK(strstr(rep, "Dream<font color='#2f6fd0'>Dial</font>") && !strstr(rep, "#f0661c"));
        free(rep);
        CHECK(http(&st, whole, strlen(whole), &rep, &rl) == 1);
        CHECK(strstr(rep, "<td bgcolor='#2f6fd0'><a href='/whole?c=") && !strstr(rep, "#f0661c"));
        free(rep);
        plat_set_vmu_blue(0);
    }
    /* header not complete yet */
    CHECK(http(&st, "GET / HTTP/1.0\r\n", 16, &rep, &rl) == 0);

    /* upload decoding */
    {
        size_t bl = dc_b64(vms, sizeof vms, b64);
        int hl = snprintf(body, sizeof body, "\r\nfilename=TESTSAVE\r\nfs=1000\r\ntm=20261210213045\r\ntp=0\r\n\r\n");
        memcpy(body + hl, b64, bl + 1);
        CHECK(vmu_decode_upload((uint8_t *)body, (size_t)hl + bl, &sv, err, sizeof err) == 0);
        CHECK(sv.len == 1000 && !memcmp(sv.vms, vms, 1000));
        CHECK(!strcmp(sv.vmu_name, "TESTSAVE") && !sv.game);
        CHECK(sv.when.year == 2026 && sv.when.month == 12 && sv.when.day == 10 && sv.when.second == 45);
        free(sv.vms);
        /* too short, no name, broken base64 */
        CHECK(vmu_decode_upload((const uint8_t *)"filename=X\n\nAAAA", 16, &sv, err, sizeof err) < 0 && strstr(err, "too short"));
        CHECK(vmu_decode_upload((const uint8_t *)"fs=3\n\nAAAA", 10, &sv, err, sizeof err) < 0 && strstr(err, "file name"));
        CHECK(vmu_decode_upload((const uint8_t *)"filename=X\n\nAAAAA", 17, &sv, err, sizeof err) < 0 && strstr(err, "base64"));
    }

    /* upload through the page, Dream Passport style multipart (no "--" on boundaries) */
    {
        size_t bl = dc_b64(vms, sizeof vms, b64);
        int n = snprintf(body, sizeof body,
                         "XyZ\r\nContent-Disposition: form-data; name=\"vmFile\"\r\n\r\n"
                         "filename=TESTSAVE\nfs=1024\ntm=20261210213045\ntp=0\n\n%s\r\nXyZ--\r\n", b64);
        int rn = snprintf(req, sizeof req, "POST /upload HTTP/1.0\r\nContent-Type: multipart/form-data; boundary=XyZ\r\n"
                          "Content-Length: %d\r\n\r\n%s", n, body);
        (void)bl;
        /* body arrives in two parts */
        CHECK(http(&st, req, (size_t)rn - 100, &rep, &rl) == 0);
        k = http(&st, req, (size_t)rn, &rep, &rl);
        CHECK(k == 1 && strstr(rep, "HTTP/1.0 302 Found") && strstr(rep, "Location: /v/?m=ok&s=TESTSAVE"));
        free(rep);
        CHECK(!strcmp(last_change, "uploaded TESTSAVE"));
    }
    snprintf(path, sizeof path, "build/vmu-test/nested/vmu/TESTSAVE.VMS");
    {
        struct stat s;
        CHECK(stat(path, &s) == 0 && s.st_size == 1024);
        CHECK(stat("build/vmu-test/nested/vmu/TESTSAVE.VMI", &s) == 0 && s.st_size == 108);
    }

    /* a second upload with the same name gets another stem; normal multipart this time */
    {
        size_t bl = dc_b64(vms, sizeof vms, b64);
        int n = snprintf(body, sizeof body,
                         "--XyZ\r\nContent-Disposition: form-data; name=\"vmFile\"; filename=\"x\"\r\n\r\n"
                         "filename=TESTSAVE\r\ntp=1\r\n\r\n%s\r\n--XyZ--\r\n", b64);
        int rn = snprintf(req, sizeof req, "POST /upload.php HTTP/1.0\r\nContent-Type: multipart/form-data; boundary=\"XyZ\"\r\n"
                          "Content-Length: %d\r\n\r\n%s", n, body);
        (void)bl;
        CHECK(http(&st, req, (size_t)rn, &rep, &rl) == 1 && strstr(rep, "302"));
        free(rep);
        CHECK(!strcmp(last_change, "uploaded TESTSAV1"));
    }

    /* the page lists both, escapes the description, links the icon */
    CHECK(http(&st, "GET /?m=ok&s=TESTSAVE HTTP/1.0\r\n\r\n", 34, &rep, &rl) == 1);
    CHECK(strstr(rep, "Backed up TESTSAVE.") != NULL);
    CHECK(strstr(rep, "Saves kept on your PC: 2 saves.") != NULL);
    CHECK(strstr(rep, "A long description &amp; &lt;tags&gt;") != NULL);
    CHECK(strstr(rep, "<img src='/icon/TESTSAVE.gif'") != NULL);
    CHECK(strstr(rep, "2026-12-10 21:30 (Thu)") != NULL);
    CHECK(strstr(rep, "GAME") != NULL && strstr(rep, "DATA") != NULL);
    free(rep);

    /* icon: GIF, 64x64 on the page */
    CHECK(http(&st, "GET /icon/TESTSAVE.gif HTTP/1.0\r\n\r\n", 35, &rep, &rl) == 1);
    {
        char *g = strstr(rep, "\r\n\r\n");
        CHECK(strstr(rep, "image/gif") && g && !memcmp(g + 4, "GIF89a", 6) && (uint8_t)g[10] == 64);
    }
    free(rep);
    CHECK(http(&st, "GET /icon/NOPE.gif HTTP/1.0\r\n\r\n", 31, &rep, &rl) == 1 && strstr(rep, "404"));
    free(rep);

    /* downloads, any case, both paths */
    CHECK(http(&st, "GET /dl/testsave.vmi HTTP/1.0\r\n\r\n", 33, &rep, &rl) == 1);
    CHECK(strstr(rep, "application/x-dreamcast-vms-info") && strstr(rep, "Content-Length: 108"));
    free(rep);
    CHECK(http(&st, "GET /uploads/TESTSAVE.VMS HTTP/1.0\r\n\r\n", 38, &rep, &rl) == 1);
    {
        char *d = strstr(rep, "\r\n\r\n");
        CHECK(strstr(rep, "Content-Length: 1024") && d && !memcmp(d + 4, vms, 1024));
    }
    free(rep);
    CHECK(http(&st, "HEAD /dl/TESTSAVE.VMS HTTP/1.0\r\n\r\n", 34, &rep, &rl) == 1);
    CHECK(rl == (size_t)(strstr(rep, "\r\n\r\n") - rep) + 4);     /* headers only */
    free(rep);
    CHECK(http(&st, "GET /dl/../etc.VMS HTTP/1.0\r\n\r\n", 31, &rep, &rl) == 1 && strstr(rep, "404"));
    free(rep);

    /* delete: confirm page, then the POST */
    CHECK(http(&st, "GET /delete?f=TESTSAV1 HTTP/1.0\r\n\r\n", 35, &rep, &rl) == 1);
    CHECK(strstr(rep, "Delete <b>") && strstr(rep, "value='TESTSAV1'"));
    free(rep);
    CHECK(http(&st, "POST /delete HTTP/1.0\r\nContent-Length: 10\r\n\r\nf=TESTSAV1", 56, &rep, &rl) == 1);
    CHECK(strstr(rep, "Location: /v/?m=del") != NULL);
    free(rep);
    CHECK(!strcmp(last_change, "deleted TESTSAV1"));
    CHECK(access("build/vmu-test/nested/vmu/TESTSAV1.VMS", F_OK) != 0);
    CHECK(http(&st, "POST /delete HTTP/1.0\r\nContent-Length: 13\r\n\r\nf=..%2Fpasswd", 59, &rep, &rl) == 1);
    free(rep);

    /* too large / empty uploads, unknown pages and methods */
    CHECK(http(&st, "POST /upload HTTP/1.0\r\nContent-Length: 9999999\r\n\r\n", 50, &rep, &rl) == 1 && strstr(rep, "400"));
    free(rep);
    /* a page we don't have (a game's old home page sent here) opens the home page */
    CHECK(http(&st, "GET /pso/index.html HTTP/1.0\r\n\r\n", 32, &rep, &rl) == 1 && rl > 12 && !memcmp(rep + 8, " 200 ", 5));
    free(rep);
    /* a missing picture stays a 404 */
    CHECK(http(&st, "GET /nothing.gif HTTP/1.0\r\n\r\n", 29, &rep, &rl) == 1 && strstr(rep, "404") && strstr(rep, "Page not found."));
    free(rep);
    CHECK(http(&st, "PUT / HTTP/1.0\r\n\r\n", 18, &rep, &rl) == 1 && strstr(rep, "501"));
    free(rep);

    /* a broken upload shows the reason on the page */
    k = snprintf(req, sizeof req, "POST /upload HTTP/1.0\r\nContent-Type: application/x-www-form-urlencoded\r\n"
                 "Content-Length: 22\r\n\r\nvmFile=filename%%3DX%%0A");
    CHECK(http(&st, req, (size_t)k, &rep, &rl) == 1 && strstr(rep, "Upload failed: the save data was too short"));
    free(rep);

    f = fopen("build/vmu-test/nested/vmu/JUNK.VMI", "wb");   /* a VMI with no VMS: ignored */
    if (f) {
        fputs("x", f);
        fclose(f);
    }
    CHECK(http(&st, "GET / HTTP/1.0\r\n\r\n", 18, &rep, &rl) == 1 && strstr(rep, "Saves kept on your PC: 1 save."));
    free(rep);
    (void)stem;

    /* a big folder (over 4000 files): every new save still gets a name of its
     * own, none overwrites another (the file list once stopped at 4000) */
    {
        vmu_store big;
        static char stems[2101][40];
        int dup = 0, fails = 0, j;
        wipe("build/vmu-test/big");
        vmu_init(&big, "build/vmu-test/big");
        memset(&sv, 0, sizeof sv);
        sv.vms = vms;
        sv.len = 512;
        strcpy(sv.vmu_name, "SAME");
        sv.when.year = 2026;
        sv.when.month = 12;
        sv.when.day = 21;
        for (k = 0; k < 2101; k++)
            if (vmu_add(&big, &sv, stems[k], sizeof stems[k]) != 0)
                fails++;
        for (k = 2000; k < 2101; k++)           /* the late ones against all */
            for (j = 0; j < k; j++)
                if (!strcmp(stems[k], stems[j]))
                    dup++;
        CHECK(fails == 0 && dup == 0);
        wipe("build/vmu-test/big");
    }

    printf("test_vmu: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}

int main(int argc, char **argv)
{
    vmu_store st;
    dpc_log_set_sink(quiet, NULL);
    if (argc == 1)
        return unit();
    if (argc >= 3)
        vmu_init(&st, argv[2]);
    if (argc == 6 && !strcmp(argv[1], "gif")) {
        /* load through the page's own icon route is scale 2 only; read files directly here */
        char p[600];
        FILE *f;
        static uint8_t vms[2 * 1024 * 1024], vmi[200];
        size_t n, vn;
        uint8_t *g;
        size_t gl;
        char name[13] = "";
        snprintf(p, sizeof p, "%s/%s.VMI", argv[2], argv[3]);
        if (!(f = fopen(p, "rb")))
            return 1;
        vn = fread(vmi, 1, sizeof vmi, f);
        fclose(f);
        snprintf(p, sizeof p, "%s/%s.VMS", argv[2], argv[3]);
        if (!(f = fopen(p, "rb")) || vn < 108)
            return 1;
        n = fread(vms, 1, sizeof vms, f);
        fclose(f);
        memcpy(name, vmi + 88, 12);
        g = vmu_icon_gif(vms, n, (vmi[100] & 2) != 0, name, atoi(argv[4]), strtol(argv[5], NULL, 0), &gl);
        if (g)
            fwrite(g, 1, gl, stdout);
        free(g);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "get")) {
        char req[1200];
        uint8_t *r;
        size_t rl;
        int n = snprintf(req, sizeof req, "GET %s HTTP/1.0\r\n\r\n", argv[3]);
        if (vmu_http(&st, (uint8_t *)req, (size_t)n, 0, &r, &rl) != 1)
            return 1;
        fwrite(r, 1, rl, stdout);
        free(r);
        return 0;
    }
    if (argc == 6 && !strcmp(argv[1], "post")) {
        /* test_vmu post DIR TARGET CONTENT-TYPE BODYFILE: a whole HTTP reply */
        static uint8_t body[1100000];
        static char req[1200000];
        FILE *f = fopen(argv[5], "rb");
        size_t bl, hl;
        uint8_t *r;
        size_t rl;
        if (!f)
            return 1;
        bl = fread(body, 1, sizeof body, f);
        fclose(f);
        hl = (size_t)snprintf(req, 4096, "POST %s HTTP/1.0\r\nContent-Type: %s\r\nContent-Length: %u\r\n\r\n",
                              argv[3], argv[4], (unsigned)bl);
        memcpy(req + hl, body, bl);
        if (vmu_http(&st, (uint8_t *)req, hl + bl, 0, &r, &rl) != 1)
            return 1;
        fwrite(r, 1, rl, stdout);
        free(r);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "page")) {
        uint8_t *r;
        size_t rl;
        const char *req = "GET / HTTP/1.0\r\n\r\n";
        char *b;
        if (vmu_http(&st, (const uint8_t *)req, strlen(req), 0, &r, &rl) != 1)
            return 1;
        b = strstr((char *)r, "\r\n\r\n");
        fwrite(b + 4, 1, rl - (size_t)(b + 4 - (char *)r), stdout);
        free(r);
        return 0;
    }
    fprintf(stderr, "usage: see the top of tests/test_vmu.c\n");
    return 2;
}
