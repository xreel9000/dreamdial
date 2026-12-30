/* SPDX-License-Identifier: MPL-2.0 */
/* test_advice.c - does a udev rule file really give the modem to the user?
 * (app/advice.c, included here for its static functions), and is the one we ship
 * right on every distro: udev drops a whole line that names a group the PC lacks.
 *   test_advice ../dreamdial/60-dreampi-modems.rules */
#include "../src/app/advice.c"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); } } while (0)

static const char *with(const char *text)
{
    static char p[] = "/tmp/test-advice-XXXXXX";
    static int fd = -1;
    FILE *f;
    if (fd < 0 && (fd = mkstemp(p)) < 0)
        exit(2);
    f = fopen(p, "w");
    fputs(text, f);
    fclose(f);
    return p;
}

#define APPLE "SUBSYSTEM==\"usb\", ATTR{idVendor}==\"05ac\", ATTR{idProduct}==\"1401\", MODE=\"0660\", "

int main(int argc, char **argv)
{
    char line[512], root[600];
    const char *p;
    int access_lines = 0;
    FILE *f;
    CHECK(rule_lists(with(APPLE "TAG+=\"uaccess\"\n"), 0x05ac, 0x1401));
    CHECK(!rule_lists(with(APPLE "TAG+=\"uaccess\"\n"), 0x17ef, 0x7000));
    CHECK(!rule_lists(with("#" APPLE "TAG+=\"uaccess\"\n"), 0x05ac, 0x1401));
    /* a group on a line of its own gives the user at the PC nothing */
    CHECK(!rule_lists(with(APPLE "GROUP=\"root\"\n"), 0x05ac, 0x1401));
    /* the 0.1.1 rule: fine where the group exists, dropped by udev where it doesn't */
    snprintf(root, sizeof root, APPLE "GROUP=\"%s\", TAG+=\"uaccess\"\n", getgrgid(0) ? getgrgid(0)->gr_name : "root");
    CHECK(rule_lists(with(root), 0x05ac, 0x1401));
    p = with(APPLE "GROUP=\"no-such-group\", TAG+=\"uaccess\"\n");
    CHECK(!rule_lists(p, 0x05ac, 0x1401));
    CHECK(rule_covers(with("SUBSYSTEM==\"tty\", KERNEL==\"ttyACM[0-9]*\", TAG+=\"uaccess\"\n"), "/dev/ttyACM0", 0, 0));
    unlink(p);

    if (argc > 1) {
        CHECK(rule_lists(argv[1], 0x05ac, 0x1401));
        CHECK(rule_lists(argv[1], 0x17ef, 0x7000));
        CHECK(rule_covers(argv[1], "/dev/ttyACM0", 0, 0));
        CHECK(rule_covers(argv[1], "/dev/ttyUSB0", 0, 0));
        f = fopen(argv[1], "r");
        CHECK(f != NULL);
        while (f && fgets(line, sizeof line, f))
            if (line[0] != '#' && strstr(line, "uaccess")) {
                access_lines++;
                CHECK(!strstr(line, "GROUP=") && !strstr(line, "OWNER="));
            }
        if (f)
            fclose(f);
        CHECK(access_lines >= 8);
    }
    printf("test_advice: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
