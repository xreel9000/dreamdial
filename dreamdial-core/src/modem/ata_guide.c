/* SPDX-License-Identifier: MPL-2.0 */
/* ata_guide.c - setting an adapter up by hand: every setting with the name its
 * web page uses, what to choose and what it does, in the order of the pages.
 * The values are the ones ata_wanted() and ata_gs_wanted() send. */
#include "ata_int.h"

#include <stdio.h>
#include <string.h>

/* {me} {gain} {line} {port} in any text are filled in */
typedef struct {
    const char *name, *value, *why;     /* name NULL: a new step, value = title, why = where / what to do */
} row;

#define STEP(title, text) {NULL, title, text}

#define WHY_ECHO "Made for voices: it takes out sound that seems to come back. A modem sends and listens at the same " \
                 "time, so this eats part of its signal."
#define WHY_SILENCE "Stops sending when nobody seems to talk. A modem needs every moment of sound; gaps can end the call."
#define WHY_CODEC "The only sound format that carries a modem: full phone quality, nothing squeezed. The others are made " \
                  "for voices and ruin modem tones."
#define WHY_FAX "Listens for fax tones and changes the sound when it thinks it hears one. A modem's tones are close " \
                "enough to set it off."
#define WHY_T38 "Turns fax sound into data and rebuilds it at the other end. That breaks a modem call."
#define WHY_PROXY "Where the adapter sends its calls: this PC. If this PC's address changes, change it here too."
#define WHY_REGISTER "Signing in is for a phone company's server. DreamDial has no accounts, so there's nothing to sign in to."
#define WHY_CALL "Lets the Dreamcast dial without signing in first. Without it there's no dial tone."
#define WHY_IMPEDANCE "The kind of phone line the adapter imitates. The right one keeps the Dreamcast from hearing its own " \
                      "signal back. A US Dreamcast wants 600."
#define WHY_VOLUME "How loud this PC sounds to the Dreamcast. Too loud distorts, too quiet drowns in noise. If V.90 " \
                   "calls keep retraining, lower the download signal level in DreamDial instead."
#define WHY_VOLUME_IN "How loud the Dreamcast sounds to this PC. 0 = passed on unchanged."
#define WHY_PACKET "How much sound goes in each network packet: 20 ms, the size DreamDial uses too."
#define WHY_JITTER "Keeps some sound in reserve so a short network hiccup isn't heard. A large reserve is safer."
#define WHY_JITTER_FIXED "Changing the reserve during a call skips or repeats a bit of sound, and the modem loses its place."
#define WHY_DIAL "Which numbers it accepts: any. DreamDial answers whatever number the Dreamcast dials."

static const row cisco[] = {
    STEP("Open the right page", "Open the adapter's web page and log in as admin. Click Voice in the menu, then Line {port} on "
         "the left (it's the PHONE{port} jack)."),
    {"Line Enable", "yes", "Turns this phone jack on."},
    STEP("Network Settings", "Still on the Line {port} page."),
    {"Network Jitter Level", "very high", WHY_JITTER},
    {"Jitter Buffer Adjustment", "no", WHY_JITTER_FIXED},
    STEP("Proxy and Registration", "Still on the Line {port} page."),
    {"Proxy", "{me}", WHY_PROXY},
    {"Register", "no", WHY_REGISTER},
    {"Make Call Without Reg", "yes", WHY_CALL},
    {"Ans Call Without Reg", "yes", "The same for calls coming in."},
    STEP("Audio Configuration", "Still on the Line {port} page."),
    {"Preferred Codec", "G711u", WHY_CODEC},
    {"Use Pref Codec Only", "yes", "Never switch to one of the other sound formats."},
    {"Silence Supp Enable", "no", WHY_SILENCE},
    {"Echo Canc Enable", "no", WHY_ECHO},
    {"FAX V21 Detect Enable", "no", WHY_FAX},
    {"FAX CNG Detect Enable", "no", "The same, for the tone a calling fax makes."},
    {"FAX Passthru Method", "None", "Never switch to fax mode during a call."},
    {"FAX Enable T38", "no", WHY_T38},
    {"Modem Line", "yes", "Tells the adapter a modem is plugged in, so it leaves the sound alone."},
    STEP("Dial Plan", "At the bottom of the Line {port} page. Then press Submit and wait for the page to come back."),
    {"Dial Plan", "(xx.)", WHY_DIAL},
    STEP("Volume and line type", "Click Regional on the left and scroll to Miscellaneous. These count for every phone jack on the "
         "adapter. Press Submit when done."),
    {"FXS Port Impedance", "{line}", WHY_IMPEDANCE},
    {"FXS Port Input Gain", "0", WHY_VOLUME_IN},
    {"FXS Port Output Gain", "{gain}", WHY_VOLUME},
    STEP("Packet size", "Click SIP on the left and look under RTP Parameters. Press Submit when done."),
    {"RTP Packet Size", "0.020", WHY_PACKET},
    STEP("Restart it", "Unplug the adapter's power, wait 5 seconds and plug it back in. It takes a minute or two to start."),
};

static const row grandstream[] = {
    STEP("Save a copy first", "Open the adapter's web page and log in as admin. Look for Download Device Configuration (or Export "
         "Backup Configuration) and save the file, so you can go back."),
    STEP("Where calls go", "Open the page of the port the Dreamcast is plugged into: FXS Port {port}. On an HT812, HT814 or HT818 "
         "most of these are under Profile 1 instead; under FXS Ports, make sure your port uses Profile 1."),
    {"Account Active", "Yes", "Turns this phone jack on."},
    {"Primary SIP Server", "{me}", WHY_PROXY},
    {"Outbound Proxy", "", "A stop on the way that phone companies use. Calls go straight to this PC, so leave it empty."},
    {"SIP User ID", "dreamcast", "A name for the calls. Any name works, but the adapter wants one."},
    {"SIP Registration", "No", WHY_REGISTER},
    {"Outgoing Call without Registration", "Yes", WHY_CALL},
    {"NAT Traversal", "No", "Only for reaching a server on the internet. This PC is on your own network."},
    {"SIP Transport", "UDP", "How call messages travel. DreamDial listens on UDP."},
    {"Use Random SIP Port", "No", "Keeps the adapter's own port the same, so Find my adapter can see it."},
    STEP("Dialing", "Further down the same page."),
    {"Early Dial", "No", "Sends the number only once it's complete."},
    {"Dial Plan", "{ x+ | \\+x+ | *x+ | *xx*x+ }", WHY_DIAL},
    STEP("Sound", "Further down the same page."),
    {"Preferred Vocoder (every choice)", "PCMU", WHY_CODEC},
    {"Voice Frames per TX", "2", WHY_PACKET},
    {"Silence Suppression (or VAD)", "No", WHY_SILENCE},
    {"SRTP Mode", "Disabled", "Scrambles the sound. DreamDial doesn't, so the two wouldn't understand each other."},
    {"Jitter Buffer Type", "Fixed", WHY_JITTER_FIXED},
    {"Jitter Buffer Length", "High", WHY_JITTER},
    STEP("Fax and echo", "Further down the same page."),
    {"Fax Mode", "Pass-Through", "T.38, the other choice, turns the sound into fax data. That breaks a modem call."},
    {"Re-INVITE After Fax Tone Detected", "Disabled", WHY_FAX},
    {"Disable Line Echo Canceller (LEC)", "Yes", WHY_ECHO " If your page says Enable Line Echo Canceller, choose No."},
    {"Disable Network Echo Suppressor", "Yes", "The same, for echo from the network side."},
    STEP("Volume and line type", "Further down the same page."),
    {"SLIC Setting", "{line}", WHY_IMPEDANCE},
    {"TX Gain", "0 dB", WHY_VOLUME_IN},
    {"RX Gain", "{gain} dB", WHY_VOLUME " If this exact number isn't in the list, take the closest."},
    STEP("Save and restart", "Press Apply (or Update), then Reboot. It takes a minute or two to start."),
};

/* Linksys PAP2T / SPA2102 / SPA3102: what ata_wanted() + ata_sipura_adjust() send. */
static const row sipura[] = {
    STEP("Open the right page", "Open the adapter's web page, choose Admin Login, then Advanced (on an SPA2102 or SPA3102, "
         "open the Voice tab). Then open the Line {port} tab (the PHONE{port} jack). SPA2102 or SPA3102 page not opening? "
         "On a phone plugged into it, dial ****, then 7932#, and press 1. Don't change anything under Router or Network."),
    {"Line Enable", "yes", "Turns this phone jack on."},
    STEP("Network Settings", "Still on the Line {port} tab."),
    {"Network Jitter Level", "very high", WHY_JITTER},
    {"Jitter Buffer Adjustment", "disable", WHY_JITTER_FIXED},
    STEP("Proxy and Registration", "Still on the Line {port} tab."),
    {"Proxy", "{me}", WHY_PROXY},
    {"Use Outbound Proxy", "no", "A stop on the way that phone companies use. Calls go straight to this PC."},
    {"Register", "no", WHY_REGISTER},
    {"Make Call Without Reg", "yes", WHY_CALL},
    {"Ans Call Without Reg", "yes", "The same for calls coming in."},
    STEP("Audio Configuration", "Still on the Line {port} tab. If your page doesn't have one of these, skip it."),
    {"Preferred Codec", "G711u", WHY_CODEC},
    {"Use Pref Codec Only", "yes", "Never switch to one of the other sound formats."},
    {"Silence Supp Enable", "no", WHY_SILENCE},
    {"Echo Canc Enable", "no", WHY_ECHO},
    {"Echo Supp Enable", "no", "Turns one direction down while the other is loud. A modem uses both at once."},
    {"FAX CED Detect Enable", "no", WHY_FAX},
    {"FAX CNG Detect Enable", "no", "The same, for the tone a calling fax makes."},
    {"FAX Passthru Method", "None", "Never switch to fax mode during a call."},
    {"FAX Enable T38", "no", WHY_T38 " A PAP2T doesn't have it."},
    STEP("Dial Plan", "Further down the Line {port} tab."),
    {"Dial Plan", "(xx.)", WHY_DIAL},
    STEP("Volume and line type", "Open the Regional tab and scroll to Miscellaneous. These count for every phone jack."),
    {"FXS Port Impedance", "{line}", WHY_IMPEDANCE},
    {"FXS Port Input Gain", "0", WHY_VOLUME_IN},
    {"FXS Port Output Gain", "{gain}", WHY_VOLUME},
    STEP("Packet size", "Open the SIP tab and look under RTP Parameters."),
    {"RTP Packet Size", "0.020", WHY_PACKET},
    STEP("Save", "Press Submit All Changes and wait for the adapter to restart."),
};

/* Obihai OBi200 / OBi202. Names from the OBi Device
 * Administration Guide. */
static const row obi[] = {
    STEP("Open its web page", "Type the adapter's address in a browser. An OBi202 keeps this page closed at first: connect "
         "a PC to its LAN jack, open 192.168.10.1, log in and turn on AccessFromWAN (or, on a phone plugged into it, dial "
         "***, then 0, then 30#, and set it to 1). If it was used before, reset it to "
         "factory settings first."),
    STEP("Save a copy first", "Log in as admin (on a new one the password is admin). Back up "
         "its configuration under System Management. For each setting below you may have to untick Default next to it."),
    STEP("Kind of service", "Open Service Providers, ITSP Profile A, General."),
    {"SignalingProtocol", "SIP", "Plain SIP calls, not Google Voice."},
    STEP("Where calls go", "Open Service Providers, ITSP Profile A, SIP."),
    {"ProxyServer", "{me}", WHY_PROXY},
    {"ProxyServerPort", "5060", "The door DreamDial listens at."},
    {"ProxyServerTransport", "UDP", "The way DreamDial listens."},
    {"OutboundProxy", "", "Another server on the way. Calls go straight to this PC."},
    STEP("The service", "Open Voice Services, SP1 Service."),
    {"Enable", "checked", "Turns the service on."},
    {"X_ServProvProfile", "A", "Uses the profile you just set."},
    {"X_RegisterEnable", "unchecked", WHY_REGISTER},
    {"X_NoRegNoCall", "unchecked", "Lets it call without being signed in anywhere."},
    {"AuthUserName", "dreamcast", "A name for the calls. Any name works, but the adapter wants one."},
    {"X_CodecProfile", "A", "Uses the sound settings below."},
    STEP("Sound", "Open Codec Profiles, Codec Profile A, G711U Codec. Untick Enable for every other codec."),
    {"Enable (G711U)", "checked", WHY_CODEC},
    {"Priority (G711U)", "1", "Tried first."},
    {"SilenceSuppression", "No", WHY_SILENCE},
    {"PacketizationPeriod", "20", WHY_PACKET},
    {"T38Enable", "No", WHY_T38},
    STEP("The phone jack", "Open Physical Interfaces, PHONE Port (on an OBi202, the PHONE{port} port)."),
    {"PrimaryLine", "SP1 Service", "Calls from the Dreamcast go out on the service above."},
    {"Impedance", "{line}", WHY_IMPEDANCE},
    {"ChannelRxGain", "0", WHY_VOLUME_IN},
    {"ChannelTxGain", "{gain}", WHY_VOLUME},
    STEP("Save and restart", "Press Submit on each page, then reboot the adapter."),
    STEP("Dialing", "An OBi can't turn its echo canceller off for good, only for one call. If calls are slow or drop, have "
         "the Dreamcast dial *01 and two commas before the number (*01,,1111111; any number works after it). *01 is Modem Call in the adapter's "
         "Star Codes list; older firmware may not have it."),
};

static const row any[] = {
    STEP("Open its web page", "Type the adapter's address in a browser and log in as the administrator. The names below differ a "
         "little from one brand to the next; look for the closest one. If there's a way to save a copy of the settings, do that "
         "first."),
    STEP("Where calls go", "Open the page of the phone port the Dreamcast is plugged into. It's often called Line, Phone, Tel or FXS, "
         "with the number printed next to the jack."),
    {"SIP server (or Proxy)", "{me}", WHY_PROXY},
    {"SIP port", "5060", "The door DreamDial listens at. 5060 is the usual one."},
    {"Register (or Registration)", "No", WHY_REGISTER},
    {"Call without registration", "Yes", WHY_CALL},
    {"Dial plan", "(xx.) or x.T", WHY_DIAL " Use the form your adapter's own example has."},
    STEP("Sound", "Often on the same page, under Audio, Voice or Codec."),
    {"Codec (or Vocoder)", "G.711 \xc2\xb5-law", WHY_CODEC " Also called G711u or PCMU. Turn the others off if you can."},
    {"Echo canceller", "Off", WHY_ECHO},
    {"Silence suppression (or VAD)", "Off", WHY_SILENCE},
    {"Comfort noise", "Off", "Plays soft hiss in quiet moments. To a modem that's just noise."},
    {"Fax detection", "Off", WHY_FAX},
    {"T.38 (fax relay)", "Off", WHY_T38},
    {"Modem line (or Modem mode)", "On", "Tells the adapter a modem is plugged in. Not every adapter has it."},
    {"Packet size (or RTP packet)", "20 ms", WHY_PACKET},
    {"Jitter buffer type", "Fixed", WHY_JITTER_FIXED},
    {"Jitter buffer size", "The largest", WHY_JITTER},
    STEP("Volume and line type", "Sometimes on a separate page, for example Regional or FXS."),
    {"Line impedance", "{line}", WHY_IMPEDANCE},
    {"Input gain (from the phone)", "0 dB", WHY_VOLUME_IN},
    {"Output gain (to the phone)", "{gain} dB", WHY_VOLUME},
    STEP("Save and restart", "Save, then restart the adapter: unplug its power, wait 5 seconds and plug it back in."),
};

typedef struct {
    const char *me, *line;
    int gain, port;
} fill;

static void text_of(const char *t, const fill *f, char *out, size_t cap)
{
    size_t o = 0;
    char num[16];
    while (*t && o + 1 < cap) {
        const char *v = NULL;
        size_t skip = 0;
        if (!strncmp(t, "{me}", skip = 4))
            v = f->me;
        else if (!strncmp(t, "{line}", skip = 6))
            v = f->line;
        else if (!strncmp(t, "{gain}", skip = 6) || !strncmp(t, "{port}", 6)) {
            snprintf(num, sizeof num, "%d", t[1] == 'g' ? f->gain : f->port);
            v = num;
        }
        if (!v) {
            out[o++] = *t++;
            continue;
        }
        t += skip;
        while (*v && o + 1 < cap)
            out[o++] = *v++;
    }
    out[o] = 0;
}

json *ata_guide(const char *model, int port, const char *me, int gain, const char *impedance)
{
    int gs = strstr(model, "Grandstream") != NULL, old = ata_sipura_of(model), ob = strstr(model, "OBi") != NULL;
    int spa = !old && strstr(model, "Cisco") != NULL;
    const row *rows = gs ? grandstream : old ? sipura : ob ? obi : spa ? cisco : any;
    size_t n = gs ? sizeof grandstream / sizeof *rows : old ? sizeof sipura / sizeof *rows
               : ob ? sizeof obi / sizeof *rows : spa ? sizeof cisco / sizeof *rows : sizeof any / sizeof *rows, k;
    json *steps = json_new(JSON_ARR), *step = NULL, *set = NULL;
    char t[600];
    fill f;
    f.me = me;
    f.gain = gain;
    f.port = port > 0 ? port : 1;
    f.line = gs ? ata_gs_line_name(impedance) : ob ? ata_obi_line(impedance)
             : spa ? ata_spa_impedance(impedance, strstr(model, "ATA 19") != NULL) : impedance;
    for (k = 0; steps && k <= n; k++) {
        json *o;
        if (k == n || !rows[k].name) {          /* the step before is complete */
            if (step) {
                json_set(step, "set", set);
                json_push(steps, step);
            }
            if (k == n)
                break;
            step = json_new(JSON_OBJ);
            set = json_new(JSON_ARR);
            if (!step || !set)
                break;
            json_set_str(step, "title", rows[k].value);
            text_of(rows[k].why, &f, t, sizeof t);
            json_set_str(step, "text", t);
            continue;
        }
        if (!(o = json_new(JSON_OBJ)))
            continue;
        json_set_str(o, "name", rows[k].name);
        text_of(rows[k].value, &f, t, sizeof t);
        json_set_str(o, "value", t);
        text_of(rows[k].why, &f, t, sizeof t);
        json_set_str(o, "why", t);
        json_push(set, o);
    }
    return steps;
}
