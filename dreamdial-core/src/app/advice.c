/* SPDX-License-Identifier: MPL-2.0 */
/* advice.c - see advice.h. The display text is "Title: what to do" (the app puts
 * the title in large letters), short enough for one line; the log has the rest. */
#ifndef _WIN32
#  define _DEFAULT_SOURCE              /* realpath */
#endif
#include "advice.h"

#include <stdio.h>
#include <string.h>

#include "log.h"
#include "../platform/plat.h"

#ifndef _WIN32
#  include <grp.h>
#  include <limits.h>
#  include <stdlib.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

#define RULE "60-dreampi-modems.rules"

#ifndef _WIN32
/* the rule file DreamDial ships: next to the program (packaged), in a share folder,
 * or in the source checkout (we are dreamdial-core/build/dreamdial-core) */
static int shipped_rule(char *out, size_t cap)
{
    static const char *const rel[] = { "/" RULE, "/../share/dreamdial/" RULE, "/../../dreamdial/" RULE };
    char exe[PATH_MAX], p[PATH_MAX + 64];
    size_t i;
    if (plat_exe_dir(exe, sizeof exe) != 0)
        return -1;
    for (i = 0; i < sizeof rel / sizeof rel[0]; i++) {
        snprintf(p, sizeof p, "%s%s", exe, rel[i]);
        if (access(p, R_OK) == 0) {
            char real[PATH_MAX];
            int n = snprintf(out, cap, "%s", realpath(p, real) ? real : p);
            return n > 0 && (size_t)n < cap ? 0 : -1;
        }
    }
    return -1;
}

static int installed_rule(char *out, size_t cap)
{
    static const char *const dirs[] = { "/etc/udev/rules.d/", "/usr/lib/udev/rules.d/", "/lib/udev/rules.d/" };
    size_t i;
    for (i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        snprintf(out, cap, "%s" RULE, dirs[i]);
        if (access(out, R_OK) == 0)
            return 0;
    }
    return -1;
}

/* 1 if this line gives the device to the user at the PC. Not when it names a group this
 * PC doesn't have: udev then drops the whole line (our rule up to 0.1.1 named plugdev,
 * which Arch, Fedora and openSUSE don't have). */
static int gives_access(const char *line)
{
    const char *g = strstr(line, "GROUP=\"");
    char name[64];
    if (line[0] == '#' || !strstr(line, "uaccess"))
        return 0;
    return !g || sscanf(g, "GROUP=\"%63[^\"]", name) != 1 || getgrnam(name) != NULL;
}

/* 1 if a line of the rule file gives access to this USB ID */
static int rule_lists(const char *path, unsigned vid, unsigned pid)
{
    char line[512], v[40], p[40];
    FILE *f = fopen(path, "r");
    int found = 0;
    if (!f)
        return 0;
    snprintf(v, sizeof v, "idVendor}==\"%04x\"", vid);
    snprintf(p, sizeof p, "idProduct}==\"%04x\"", pid);
    while (!found && fgets(line, sizeof line, f))
        found = strstr(line, v) && strstr(line, p) && gives_access(line);
    fclose(f);
    return found;
}

/* 1 if this ttyS port sits on a PCI modem or PCI serial card (what the rule covers;
 * the motherboard's own COM ports aren't) */
static int pci_serial_port(const char *base)
{
    char p[300], cls[32] = "";
    FILE *f;
    snprintf(p, sizeof p, "/sys/class/tty/%s/device/class", base);
    if (!(f = fopen(p, "r")))
        return 0;
    if (!fgets(cls, sizeof cls, f))
        cls[0] = 0;
    fclose(f);
    return !strncmp(cls, "0x0703", 6) || !strncmp(cls, "0x0700", 6);
}

/* 1 if the rule file gives this port to the user: by its kind (any ttyACM / ttyUSB, so
 * every USB modem; a ttyS on a PCI card), or by the modem's USB ID (the Apple modem,
 * which has no port). An older rule that only listed a few models doesn't cover the kind. */
static int rule_covers(const char *path, const char *port, unsigned vid, unsigned pid)
{
    static const char *const kinds[] = { "ttyACM", "ttyUSB", "ttyS" };
    const char *base = port ? strrchr(port, '/') : NULL;
    char line[512], want[40];
    size_t i;
    base = base ? base + 1 : port;
    for (i = 0; base && i < sizeof kinds / sizeof kinds[0]; i++)
        if (!strncmp(base, kinds[i], strlen(kinds[i]))) {
            if (!strcmp(kinds[i], "ttyS") && !pci_serial_port(base))
                return 0;
            FILE *f = fopen(path, "r");
            int found = 0;
            snprintf(want, sizeof want, "KERNEL==\"%s", kinds[i]);
            while (f && !found && fgets(line, sizeof line, f))
                found = strstr(line, want) && gives_access(line);
            if (f)
                fclose(f);
            return found;
        }
    return vid && rule_lists(path, vid, pid);
}

/* the commands that install the rule; the path in single quotes (it may have spaces) */
static void fix_install_rule(const char *shipped, const char *then)
{
    const char *appimage = getenv("APPIMAGE");          /* set by the AppImage's starter */
    dpc_fix("Install DreamDial's modem rule (one time). In a terminal:");
    if (appimage && appimage[0] == '/') {               /* root can't read inside the AppImage */
        dpc_fix("  '%s' --install-modem-rule", appimage);
        dpc_fix("%s", then);
        return;
    }
    dpc_fix("  sudo install -m644 '%s' /etc/udev/rules.d/", shipped);
    dpc_fix("  sudo udevadm control --reload");
    dpc_fix("%s", then);
}

/* Without the rule file (not found next to the program): the one line of it this
 * modem needs, written by the command itself. NULL if no line fits (a motherboard
 * serial port). */
static const char *rule_line_for(const char *port, unsigned vid, unsigned pid)
{
    static char line[200];
    const char *base = port ? strrchr(port, '/') : NULL;
    base = base ? base + 1 : port;
    if (base && !strncmp(base, "ttyACM", 6))
        return "SUBSYSTEM==\"tty\", KERNEL==\"ttyACM[0-9]*\", TAG+=\"uaccess\"";
    if (base && !strncmp(base, "ttyUSB", 6))
        return "SUBSYSTEM==\"tty\", KERNEL==\"ttyUSB[0-9]*\", TAG+=\"uaccess\"";
    if (vid && !port) {
        snprintf(line, sizeof line, "SUBSYSTEM==\"usb\", ENV{DEVTYPE}==\"usb_device\", ATTR{idVendor}==\"%04x\", "
                                    "ATTR{idProduct}==\"%04x\", TAG+=\"uaccess\"", vid, pid);
        return line;
    }
    return NULL;
}

static void fix_write_rule(const char *line, const char *then)
{
    dpc_fix("Give your account the modem (one time). In a terminal:");
    dpc_fix("  echo '%s' | sudo tee /etc/udev/rules.d/" RULE, line);
    dpc_fix("  sudo udevadm control --reload");
    dpc_fix("%s", then);
}
#endif

#ifndef _WIN32
static char g_text[200];          /* a display text with a group name in it */
#endif

const char *advice_modem_open(const char *port, const char *err, int why)
{
    switch (why) {
    case PLAT_OPEN_BUSY:
        dpc_log(LOG_ERROR, "Can't open the modem: another program is using it.");
#ifdef _WIN32
        dpc_fix("Close other programs that use the modem (another DreamDial, a terminal or fax program),");
        dpc_fix("or unplug the modem and plug it back in. Then press Start.");
#else
        dpc_fix("Close other modem programs (minicom, screen, another DreamDial), or unplug the modem and plug it back in.");
        dpc_fix("Then press Start.");
#endif
        dpc_details("open %s: %s", port, err);
        return "Modem in use: Another program has the modem. Close it, then press Start.";
    case PLAT_OPEN_GONE:
        dpc_log(LOG_ERROR, "The modem isn't there any more (%s).", port);
        dpc_fix("Check that the modem is plugged in, then press Start.");
        dpc_details("open %s: %s", port, err);
        return "No modem: Plug the modem in, then press Start.";
    case PLAT_OPEN_DENIED:
        return advice_no_permission(port, 0, 0);
    default:
        /* a reason we don't recognise: say so; replugging is only worth a try */
        dpc_log(LOG_ERROR, "Can't open the modem: unknown error.");
        dpc_fix("Unplug the modem, plug it back in, and press Start.");
        dpc_fix("If it keeps happening, please send us the log file.");
        dpc_details("open %s: %s", port, err);
        return "Modem error: Unplug the modem, plug it back in, then press Start.";
    }
}

const char *advice_modem_lost(const char *port, const char *err)
{
    dpc_log(LOG_ERROR, "The modem stopped answering, and opening it again failed.");
    dpc_fix("Check its USB plug (a port on the PC, not a hub). Unplug it, plug it back in, and press Start.");
    dpc_details("reopen %s: %s", port, err ? err : "failed");
    return "Modem lost: The modem stopped answering. Check its USB plug, then press Start.";
}

const char *advice_no_modem(void)
{
    dpc_log(LOG_ERROR, "No modem found.");
    dpc_fix("Plug in the modem (a USB voice modem, or the Apple USB Modem), then press Start.");
    dpc_fix("Using a phone adapter (ATA) instead? Pick it in Settings, Modem.");
    return "No modem: Plug in the modem, then press Start.";
}

const char *advice_no_permission(const char *port, unsigned vid, unsigned pid)
{
#ifdef _WIN32
    (void)vid;
    (void)pid;
    dpc_log(LOG_ERROR, "Windows didn't let DreamDial open the modem (%s).", port);
    dpc_fix("Unplug the modem, plug it back in, and press Start.");
    return "No permission: Unplug the modem, plug it back in, then press Start.";
#else
    char shipped[PATH_MAX], installed[PATH_MAX];
    struct stat st;
    const struct group *g = port && stat(port, &st) == 0 ? getgrgid(st.st_gid) : NULL;
    const char *grp = g && strcmp(g->gr_name, "root") ? g->gr_name : NULL;
    int have_shipped = shipped_rule(shipped, sizeof shipped) == 0;
    int have_installed = installed_rule(installed, sizeof installed) == 0;
    /* does the rule cover this modem? (a built-in serial port, ttyS*: it can't) */
    int inst_covers = have_installed && rule_covers(installed, port, vid, pid);
    int ship_covers = have_shipped && rule_covers(shipped, port, vid, pid);

    dpc_log(LOG_ERROR, "This PC doesn't let DreamDial use the modem yet.");
    if (inst_covers) {
        /* the rule is there and names it: it only applies when the modem is plugged in */
        dpc_fix("Unplug the modem and plug it back in (DreamDial's modem rule applies when it's plugged in).");
        dpc_fix("Then press Start.");
        if (grp)
            dpc_fix("Still no luck? Add yourself to the '%s' group: sudo usermod -aG %s $USER, then log out and back in.",
                    grp, grp);
        dpc_details("open %s: permission denied; rule %s is installed", port, installed);
        return "No permission: Unplug the modem, plug it back in, then press Start.";
    }
    if (ship_covers) {
        /* not installed, or an older copy that doesn't cover this modem: install this one */
        fix_install_rule(shipped, "Then unplug the modem, plug it back in, and press Start.");
        dpc_details("open %s: permission denied; group %s; rule %s", port, g ? g->gr_name : "?",
                    have_installed ? "installed is out of date" : "not installed");
        return "No permission: Install DreamDial's modem rule: the commands are in the log below.";
    }
    if (grp) {
        dpc_fix("Add yourself to the modem group (one time). In a terminal:");
        dpc_fix("  sudo usermod -aG %s $USER", grp);
        dpc_fix("Then log out and back in, and press Start.");
        dpc_details("open %s: permission denied; group %s; DreamDial's modem rule doesn't cover this port", port, grp);
        snprintf(g_text, sizeof g_text, "No permission: Add yourself to the '%s' group: the command is in the log below.", grp);
        return g_text;
    }
    if (rule_line_for(port, vid, pid)) {
        fix_write_rule(rule_line_for(port, vid, pid), "Then unplug the modem, plug it back in, and press Start.");
        dpc_details("open %s: permission denied; DreamDial's rule file not found", port);
        return "No permission: Give your account the modem: the commands are in the log below.";
    }
    dpc_fix("Ask your system to let your account use %s (a udev rule or its group), then press Start.", port);
    dpc_details("open %s: permission denied; no DreamDial modem rule found", port);
    return "No permission: Your account can't use the modem yet. See the steps in the log below.";
#endif
}

const char *advice_apple_open(int present, int denied, const char *err)
{
    if (!present) {
        dpc_log(LOG_ERROR, "The Apple USB Modem isn't plugged in.");
        dpc_fix("Plug it into a USB port on the PC (not a hub), then press Start.");
        dpc_details("%s", err);
        return "No modem: Plug in the Apple USB Modem, then press Start.";
    }
#ifdef _WIN32
    (void)denied;
    dpc_log(LOG_ERROR, "Can't use the Apple USB Modem.");
    dpc_fix("Unplug it, plug it back in, and press Start.");
    dpc_details("%s", err);
    return "Modem error: Unplug the Apple USB Modem, plug it back in, then press Start.";
#else
    {
        char shipped[PATH_MAX], installed[PATH_MAX];
        int have_installed = installed_rule(installed, sizeof installed) == 0;
        if (denied && !(have_installed && rule_lists(installed, 0x05ac, 0x1401))) {
            /* the Apple modem is used straight over USB: it has no port with a group to join */
            dpc_log(LOG_ERROR, "This PC doesn't let DreamDial use the Apple USB Modem yet.");
            if (shipped_rule(shipped, sizeof shipped) == 0)
                fix_install_rule(shipped, "Then unplug the modem, plug it back in, and press Start.");
            else
                fix_write_rule(rule_line_for(NULL, 0x05ac, 0x1401), "Then unplug the modem, plug it back in, and press Start.");
            dpc_details("%s; rule %s", err, have_installed ? "installed is out of date" : "not installed");
            return "No permission: Install DreamDial's modem rule: the commands are in the log below.";
        }
        if (denied) {
            dpc_log(LOG_ERROR, "This PC doesn't let DreamDial use the Apple USB Modem yet.");
            dpc_fix("Unplug the modem and plug it back in (DreamDial's modem rule applies when it's plugged in).");
            dpc_fix("Then press Start.");
            /* the rule goes by who sits at the PC (logind); without that, or over ssh, by plugdev */
            dpc_fix("Still no luck? In a terminal:");
            dpc_fix("  sudo groupadd -f -r plugdev && sudo usermod -aG plugdev $USER && sudo udevadm control --reload");
            dpc_fix("Then log out and back in, and plug the modem back in.");
            dpc_details("%s; permission denied; rule %s is installed", err, installed);
            return "No permission: Unplug the modem, plug it back in, then press Start.";
        }
        dpc_log(LOG_ERROR, "Can't use the Apple USB Modem: another program has it.");
        dpc_fix("Close other programs that use it (another DreamDial), unplug it, plug it back in, and press Start.");
        dpc_details("%s", err);
        return "Modem in use: Close other programs that use the modem, replug it, then press Start.";
    }
#endif
}

/* usb_gone: a USB command failed or transfers ended, else it sent no sound for 5 s */
const char *advice_apple_lost(int usb_gone)
{
    dpc_log(LOG_ERROR, usb_gone ? "The Apple USB Modem was unplugged or stopped answering on USB."
                                : "The Apple USB Modem stopped sending sound.");
    dpc_fix("Unplug it, wait 5 seconds, plug it back in (a port on the PC, not a hub), then press Start.");
    dpc_details(usb_gone ? "USB command failed or transfers ended" : "no USB audio for 5 s");
    return "Modem lost: Unplug the Apple USB Modem, plug it back in, then press Start.";
}
