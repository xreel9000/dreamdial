/* SPDX-License-Identifier: MPL-2.0 */
/* test_ata.c - the phone adapter helpers' pure parts (src/modem/ata.c). Expected
 * values come from dreamdial_ata.py (the archived Python app), so the
 * two stay in step. The network parts are tested end to end in test_gui.py
 * against tests/fake_spa.py. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/modem/ata_int.h"

static int fails, checks;

#define CHECK(cond)                                                       \
    do {                                                                  \
        checks++;                                                         \
        if (!(cond)) {                                                    \
            fails++;                                                      \
            fprintf(stderr, "%s:%d: FAILED: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                 \
    } while (0)

static void test_hash(void)
{
    char h[33];
    ata_login_hash("admin", h);
    CHECK(!strcmp(h, "498836900e3cb4d343b96f3f1c578f4a"));
    ata_login_hash("secret", h);
    CHECK(!strcmp(h, "2b6ef37dac688467e111c341c54f3949"));
    ata_login_hash("abcdefghijkl", h);
    CHECK(!strcmp(h, "e795875a120f0aa0314a710fc3b84650"));
    ata_login_hash("p@ss w\xc3\xb6rd", h);       /* counts letters, not bytes */
    CHECK(!strcmp(h, "f5a5c22fff19e6472a11dd4ed8fc2185"));
    ata_login_hash("", h);
    CHECK(h[0] == 0);
}

static void test_uptime(void)
{
    CHECK(ata_parse_uptime("3 days and 22:44:37") == 341077);
    CHECK(ata_parse_uptime("22:44:37") == 81877);
    CHECK(ata_parse_uptime("1 day 00:00:05") == 86405);
    CHECK(ata_parse_uptime("uptime 5days, 1:02:03") == 435723);
    CHECK(ata_parse_uptime("x") == -1);
    CHECK(ata_parse_uptime("12:3:45") == -1);
    CHECK(ata_parse_uptime("7 days") == -1);
    CHECK(ata_parse_uptime("") == -1);
    CHECK(ata_parse_uptime(NULL) == -1);
    CHECK(ata_parse_uptime("99999999999999999999:00:00") > 0);    /* no overflow */
}

static void test_profile(void)
{
    char m[64];
    CHECK(ata_profile_of("Cisco/SPA112-1.4.1(SR5)", m, sizeof m) && !strcmp(m, "Cisco SPA112"));
    CHECK(ata_profile_of("Linksys/SPA122-1.1", m, sizeof m) && !strcmp(m, "Cisco SPA122"));
    CHECK(ata_profile_of("cisco/spa112", m, sizeof m) && !strcmp(m, "Cisco SPA112"));
    CHECK(!ata_profile_of("Cisco/SPA1122", m, sizeof m));
    CHECK(ata_profile_of("Cisco/ATA192-MPP-11-1-0MPP-16", m, sizeof m) && !strcmp(m, "Cisco ATA 192"));
    CHECK(!ata_profile_of("Cisco/ATA191-12.0.1", m, sizeof m));     /* not the multiplatform one */
    CHECK(!ata_profile_of("Cisco/ATA192-MP", m, sizeof m));
    {   /* empty settings written short */
        static const char f[] = "<Proxy_1_ ua=\"na\"/>\n<A ua=\"na\">x</A>", p[] = "<P47/>\n  <P48>y</P48>";
        json *c = ata_parse_flat(f, sizeof f - 1);
        CHECK(json_get(c, "Proxy_1_") && !*json_get_str(c, "Proxy_1_", "?") && !strcmp(json_get_str(c, "A", ""), "x"));
        json_free(c);
        c = ata_parse_status(p, sizeof p - 1);
        CHECK(json_get(c, "P47") && !*json_get_str(c, "P47", "?") && !strcmp(json_get_str(c, "P48", ""), "y"));
        json_free(c);
    }
    CHECK(!ata_profile_of("xCisco/SPA112", m, sizeof m));
    CHECK(!ata_profile_of("Grandstream HT802", m, sizeof m));
    CHECK(!ata_profile_of("", m, sizeof m));
}

static void test_wanted_check(void)
{
    static const char *const want[][2] = {
        {"Modem_Line_2_", "Yes"}, {"Echo_Canc_Enable_2_", "No"}, {"Silence_Supp_Enable_2_", "No"},
        {"Preferred_Codec_2_", "G711u"}, {"Use_Pref_Codec_Only_2_", "Yes"}, {"FAX_Enable_T38_2_", "No"},
        {"FAX_Passthru_Method_2_", "None"}, {"FAX_CNG_Detect_Enable_2_", "No"}, {"FAX_V21_Detect_Enable_2_", "No"},
        {"Network_Jitter_Level_2_", "very high"}, {"Jitter_Buffer_Adjustment_2_", "No"}, {"Proxy_2_", "10.0.0.5"},
        {"Register_2_", "No"}, {"Make_Call_Without_Reg_2_", "Yes"}, {"Ans_Call_Without_Reg_2_", "Yes"},
        {"Dial_Plan_2_", "(xx.)"}, {"FXS_Port_Input_Gain", "0"}, {"FXS_Port_Output_Gain", "-6"},
        {"FXS_Port_Impedance", "900"}, {"RTP_Packet_Size", "0.020"}};
    json *w = ata_wanted(2, "10.0.0.5", -6, "900"), *cfg, *bad;
    size_t k;
    char *xml;
    CHECK(w && w->len == 20);
    for (k = 0; w && k < 20 && k < w->len; k++)
        CHECK(!strcmp(w->keys[k], want[k][0]) && !strcmp(w->items[k].str, want[k][1]));

    /* everything wanted, written the adapter's way (case, numbers) */
    cfg = json_new(JSON_OBJ);
    for (k = 0; k < 20; k++)
        json_set_str(cfg, want[k][0], want[k][1]);
    json_set_str(cfg, "FXS_Port_Output_Gain", " -6.0 ");
    json_set_str(cfg, "Modem_Line_2_", "yes");
    json_set_str(cfg, "RTP_Packet_Size", ".02");
    bad = ata_check(w, cfg);
    CHECK(bad && bad->len == 0);
    json_free(bad);
    json_set_str(cfg, "Proxy_2_", "10.0.0.6");
    json_remove(cfg, "Dial_Plan_2_");
    json_set_str(cfg, "FXS_Port_Impedance", "900x");
    bad = ata_check(w, cfg);
    CHECK(bad && bad->len == 3 && !strcmp(bad->items[0].str, "Proxy_2_") && !strcmp(bad->items[1].str, "Dial_Plan_2_") &&
          !strcmp(bad->items[2].str, "FXS_Port_Impedance"));
    json_free(bad);

    xml = ata_profile_xml(w);
    CHECK(xml && strstr(xml, "<Dial_Plan_2_ ua=\"na\">(xx.)</Dial_Plan_2_>") &&
          strstr(xml, "<flat-profile>\n") && strstr(xml, "</flat-profile>\n"));
    free(xml);
    json_set_str(cfg, "X_", "a<b&c>");
    xml = ata_profile_xml(cfg);
    CHECK(xml && strstr(xml, ">a&lt;b&amp;c&gt;</X_>"));
    {   /* and back */
        json *back = xml ? ata_parse_flat(xml, strlen(xml)) : NULL;
        CHECK(back && !strcmp(json_get_str(back, "X_", ""), "a<b&c>") && back->len == cfg->len);
        json_free(back);
    }
    free(xml);
    json_free(cfg);
    json_free(w);
}

static void test_parse(void)
{
    static const char flat[] =
        "<flat-profile>\n"
        "<Line_Enable_1_ ua=\"na\">Yes</Line_Enable_1_>\n"
        "<Line_Enable_2_ ua=\"na\">Yes</Line_Enable_2_>\n"
        "<Proxy_1_  ua=\"rw\">sip.example.com&amp;x &#60;&#x3e;</Proxy_1_>\n"
        "<Dial-Plan ua=\"na\"></Dial-Plan>\n"
        "<Bad_ ua=\"na\">x</Other_>\n"
        "<NoUa>y</NoUa>\n"
        "<Cut_ ua=\"na\">z";
    static const char status[] =
        "<status><Elapsed_Time>3 days and 01:00:00</Elapsed_Time><MAC_Address>34:db:fd:00:00:01</MAC_Address>"
        "<Hook_State_1_ x=\"1\">On</Hook_State_1_><Empty></Empty><Trailing>t";
    json *f = ata_parse_flat(flat, sizeof flat - 1), *s;
    CHECK(f && f->len == 4);
    CHECK(!strcmp(json_get_str(f, "Proxy_1_", ""), "sip.example.com&x <>"));
    CHECK(json_get(f, "Dial-Plan") && !strcmp(json_get_str(f, "Dial-Plan", "?"), ""));
    CHECK(!json_get(f, "Bad_") && !json_get(f, "NoUa") && !json_get(f, "Cut_"));
    CHECK(ata_ports_in(f) == 2);
    json_set_str(f, "Line_Enable_40_", "Yes");
    CHECK(ata_ports_in(f) == ATA_MAX_PORTS);
    json_set_str(f, "Line_Enable_x_", "Yes");
    CHECK(ata_ports_in(f) == ATA_MAX_PORTS);
    json_free(f);
    f = json_new(JSON_OBJ);
    CHECK(ata_ports_in(f) == 0);
    json_free(f);

    s = ata_parse_status(status, sizeof status - 1);
    CHECK(s && ata_parse_uptime(json_get_str(s, "Elapsed_Time", "")) == 3 * 86400 + 3600);
    CHECK(!strcmp(json_get_str(s, "MAC_Address", ""), "34:db:fd:00:00:01"));
    CHECK(!strcmp(json_get_str(s, "Hook_State_1_", ""), "On"));
    CHECK(json_get(s, "Empty") && !json_get(s, "Trailing"));
    json_free(s);
    /* nothing at all, and junk */
    f = ata_parse_flat("", 0);
    CHECK(f && f->len == 0);
    json_free(f);
    f = ata_parse_flat("<<<<a ua=\"", 10);
    CHECK(f && f->len == 0);
    json_free(f);
}

static void test_provider(void)
{
    json *c = json_new(JSON_OBJ);
    char why[300];
    CHECK(!ata_provider_use(c, "10.0.0.5", why, sizeof why));
    json_set_str(c, "Register_1_", "Yes");
    json_set_str(c, "User_ID_1_", "5551234");
    json_set_str(c, "Proxy_1_", "10.0.0.5:5060");          /* us: fine */
    CHECK(!ata_provider_use(c, "10.0.0.5", why, sizeof why));
    json_set_str(c, "Proxy_2_", "voip.example.com");
    json_set_str(c, "Register_2_", "yes");
    json_set_str(c, "User_ID_2_", "x");
    CHECK(ata_provider_use(c, "10.0.0.5", why, sizeof why) &&
          !strcmp(why, "Phone 2 is signed in to a phone service (voip.example.com)."));
    json_free(c);
    c = json_new(JSON_OBJ);
    json_set_str(c, "Provision_Enable", "Yes");
    json_set_str(c, "Profile_Rule", "/spa$PSN.cfg");                    /* the factory rule: local */
    CHECK(!ata_provider_use(c, "10.0.0.5", why, sizeof why));
    json_set_str(c, "Profile_Rule", " [--key abc] HTTPS://prov.example.com/spa.cfg?mac=1");
    CHECK(ata_provider_use(c, "10.0.0.5", why, sizeof why) &&
          !strcmp(why, "Its settings are managed remotely ( [--key abc] HTTPS://prov.example.com/spa.cfg)."));
    json_set_str(c, "Provision_Enable", "No");
    CHECK(!ata_provider_use(c, "10.0.0.5", why, sizeof why));
    json_free(c);
}

static void test_gs(void)
{
    char m[64], why[300];
    json *w, *c;
    CHECK(ata_gs_model_of("Grandstream HT802V2 1.0.15.7", m, sizeof m) == 2 && !strcmp(m, "Grandstream HT802V2"));
    CHECK(ata_gs_model_of("Grandstream HT801V2 1.0.9.3", m, sizeof m) == 1);
    CHECK(ata_gs_model_of("Grandstream HT802 1.0.65.5", m, sizeof m) == 0 && !strcmp(m, "Grandstream HT802"));
    CHECK(ata_gs_model_of("Grandstream HT812V2 1.0.15.7", m, sizeof m) == 2);
    CHECK(ata_gs_model_of("Grandstream HT818V2 1.0.15.7", m, sizeof m) == 2);
    CHECK(ata_gs_model_of("Grandstream HT814 1.0.65.5", m, sizeof m) == 0);
    CHECK(ata_gs_model_of("Grandstream HT813 1.0.19.6", m, sizeof m) == 0);
    CHECK(ata_gs_model_of("Cisco/SPA112-1.4.1", m, sizeof m) == -1);
    CHECK(ata_gs_uptime("21:06:47 up 22 days") == 22 * 86400L);
    CHECK(ata_gs_uptime("21:06:47 up 22 days,  3:04") == 22 * 86400L + 3 * 3600 + 240);
    CHECK(ata_gs_uptime("21:06:47 up 5 min") == 300);
    CHECK(ata_gs_uptime("21:06:47 up 1:02") == 3720);
    CHECK(ata_gs_uptime("21:06:47") == -1);
    CHECK(ata_gs_uptime("up x") == -1 && ata_gs_uptime(NULL) == -1);
    w = ata_gs_wanted(1, 0, "10.0.0.5", -9, "370+620||310nF", NULL);
    CHECK(w && !strcmp(json_get_str(w, "P47", ""), "10.0.0.5") && !strcmp(json_get_str(w, "P249", ""), "17") &&
          !strcmp(json_get_str(w, "P854", ""), "8"));
    json_free(w);
    w = ata_gs_wanted(2, 0, "10.0.0.5", 0, "600", NULL);
    CHECK(w && !strcmp(json_get_str(w, "P747", ""), "10.0.0.5") && !json_get(w, "P47") && !json_get(w, "P763"));
    /* set up for this PC, or never set up: not a phone company */
    json_set_str(w, "P731", "1");
    CHECK(!ata_gs_provider_use(w, "10.0.0.5", why, sizeof why));
    json_set_str(w, "P747", "10.0.0.50");
    CHECK(ata_gs_provider_use(w, "10.0.0.5", why, sizeof why) && strstr(why, "Phone 2"));
    json_free(w);
    /* HT81x V2: the account is on the phone port, which picks a profile */
    w = ata_gs_wanted(2, 1, "10.0.0.5", 0, "600", NULL);
    CHECK(w && !strcmp(json_get_str(w, "P4061", ""), "dreamcast") && !strcmp(json_get_str(w, "P4151", ""), "1") &&
          !strcmp(json_get_str(w, "P4596", ""), "1") && !json_get(w, "P735") && !json_get(w, "P4060"));
    json_set_str(w, "P731", "1");
    json_set_str(w, "P747", "voip.example.com");
    CHECK(ata_gs_provider_use(w, "10.0.0.5", why, sizeof why) && strstr(why, "Profile 2"));
    json_remove(w, "P4151");                               /* it doesn't say which profile: could be this one */
    CHECK(ata_gs_provider_use(w, "10.0.0.5", why, sizeof why) && strstr(why, "Profile 2"));
    json_set_str(w, "P4151", "");
    CHECK(ata_gs_provider_use(w, "10.0.0.5", why, sizeof why));
    json_set_str(w, "P4151", "0");                          /* nobody uses profile 2 */
    CHECK(!ata_gs_provider_use(w, "10.0.0.5", why, sizeof why));
    json_free(w);
    c = json_new(JSON_OBJ);
    json_set_str(c, "P47", "");
    CHECK(!ata_gs_wanted(1, 0, "10.0.0.5", 0, "600", c));      /* lacks what we need */
    json_free(c);
    CHECK(!strcmp(ata_gs_label("P283"), "Volume to the phone") && !strcmp(ata_gs_label("P1"), "P1"));
}

/* The guide must say what the automatic setup sends: same settings, same values. */
static void test_guide(void)
{
    json *w = ata_wanted(2, "10.0.0.5", -6, "900"), *g = ata_guide("Cisco SPA112", 2, "10.0.0.5", -6, "900");
    size_t k, i, j, seen = 0, total = 0;
    CHECK(w && g && g->len > 3);
    for (i = 0; g && i < g->len; i++) {
        const json *set = json_get(&g->items[i], "set");
        CHECK(!strchr(json_get_str(&g->items[i], "text", "{"), '{'));
        total += set ? set->len : 0;
        for (j = 0; set && j < set->len; j++) {
            const char *name = json_get_str(&set->items[j], "name", ""), *v = json_get_str(&set->items[j], "value", "");
            CHECK(json_get_str(&set->items[j], "why", "")[0]);
            for (k = 0; k < w->len; k++) {
                size_t n = strlen(name), c;
                int same = !strncmp(w->keys[k], name, 0) && strlen(w->keys[k]) >= n;
                for (c = 0; same && c < n; c++)
                    same = w->keys[k][c] == (name[c] == ' ' ? '_' : name[c]);
                if (same && (!w->keys[k][n] || !strcmp(w->keys[k] + n, "_2_"))) {
                    char low[64];
                    seen++;
                    snprintf(low, sizeof low, "%s", json_get_str(w, w->keys[k], ""));
                    if (low[0] == 'Y' || (low[0] == 'N' && low[2] == 0))
                        low[0] = (char)(low[0] + 32);   /* the page says yes / no */
                    CHECK(!strcmp(low, v));
                }
            }
        }
    }
    CHECK(seen == w->len && total == w->len + 1);       /* + Line Enable */
    json_free(w);
    json_free(g);
    for (i = 0; i < 2; i++) {
        g = ata_guide(i ? "Grandstream HT802" : "", 0, "10.0.0.5", -3, "600");
        CHECK(g && g->len >= 4);
        json_free(g);
    }
}

/* PAP2T / SPA2102 / SPA3102: names, the page reader, their settings, the login. */
static void test_sipura(void)
{
    static const char page[] =
        "<html><head><style>x{a:'<input value=\"no\">'}</style></head><body>Proxy:<input name=1 value=outside>"
        "<div class=\"tab-page\" id=\"Info\"><table><tr><td>MAC Address:<td><font color=darkblue>AABB</font>"
        "<td>Elapsed Time:</td><td><font color=darkblue>00:00:46</font></tr><tr><td>Line 2 Status</tr>"
        "<tr><td>Hook State:</td><td><font>On</font></td><td>User ID:</td><td><font></font></td></tr></table></div>"
        "<div class=\"tab-page\" id=\"System\"><table><tr><td>Static IP:</td><td><input name=2 value=1.2.3.4></table></div>"
        "<div class='tab-page' id='Line 1' style='display: none;'><table><tr><td>Line Enable:<td>"
        "<select name=3><option value=1>yes<option selected value=0>no</select><td>Dial Plan:<td>"
        "<input class=c name=\"4\" value=\"(&lt;#:&gt;|x>.)\"><tr><td>Register:<td><select name=5><option "
        "value=\"1\">yes</option><option value=\"0\">no</option></select><td>Admin Passwd:<td><input type=password "
        "name=6 value=x><td>Proxy:<td><input name=7 maxlength=9></tr></table></div>"
        "<div class=\"tab-page\" id=\"PSTN Line\"><table><tr><td>Proxy:<td><input name=8 value=gw></table></div>"
        "<div class=\"tab-page\" id=\"User 1\"><table><tr><td>Cfwd All Dest:<td><input name=9 value=1></table></div>";
    static const char *const digest = "Digest realm=\"spa\", nonce=\"n1\", opaque=\"o\", qop=\"auth,auth-int\"";
    char m[64], out[600], cut[sizeof page];
    const char *missing;
    size_t k, i, j, seen = 0;
    json *c, *w, *g;
    CHECK(ata_profile_of("Linksys/PAP2T-5.1.6(LS)", m, sizeof m) && !strcmp(m, "Linksys PAP2T"));
    CHECK(ata_profile_of("Linksys/SPA2102-5.2.5", m, sizeof m) && !strcmp(m, "Linksys SPA2102"));
    CHECK(ata_profile_of("Cisco/SPA3102-5.1.10(GW)", m, sizeof m) && !strcmp(m, "Linksys SPA3102"));
    CHECK(!ata_profile_of("Linksys/PAP2-3.1.9", m, sizeof m) && !ata_profile_of("Linksys/SPA21020", m, sizeof m));

    c = ata_parse_web(page, sizeof page - 1);
    CHECK(c && !strcmp(json_get_str(c, "MAC_Address", ""), "AABB") && !strcmp(json_get_str(c, "Hook_State_2_", ""), "On"));
    CHECK(!strcmp(json_get_str(c, "Line_Enable_1_", ""), "No") && !strcmp(json_get_str(c, "Register_1_", ""), "Yes"));
    CHECK(!strcmp(json_get_str(c, "Dial_Plan_1_", ""), "(<#:>|x>.)"));
    CHECK(json_get(c, "Proxy_1_") && !*json_get_str(c, "Proxy_1_", "?") && !strcmp(json_get_str(c, "Proxy_PSTN_", ""), "gw"));
    CHECK(!json_get(c, "Static_IP") && !json_get(c, "Proxy") && !json_get(c, "Admin_Passwd_1_") &&
          !json_get(c, "Cfwd_All_Dest"));
    CHECK(ata_ports_in(c) == 1);
    json_set_str(c, "Register_PSTN_", "Yes");
    json_set_str(c, "User_ID_PSTN_", "5");
    CHECK(ata_provider_use(c, "10.0.0.5", out, sizeof out) && strstr(out, "Line socket"));
    json_free(c);
    for (k = 0; k < sizeof page; k++) {        /* cut off anywhere */
        memcpy(cut, page, k);
        c = ata_parse_web(cut, k);
        CHECK(c != NULL);
        json_free(c);
    }

    /* what we want of one: the guide says the same */
    w = ata_wanted(2, "10.0.0.5", -6, "900");
    c = json_new(JSON_OBJ);
    CHECK(!ata_sipura_adjust(w, 2, SIPURA_PAP2T, c, &missing) && missing);
    json_free(w);
    w = ata_wanted(2, "10.0.0.5", -6, "900");
    for (k = 0; k < w->len; k++)
        json_set_str(c, w->keys[k], "x");
    for (k = 0; k < SIPURA_EXTRAS; k++) {
        snprintf(m, sizeof m, "%s_2_", ata_sipura_extras[k]);
        json_set_str(c, m, "x");
    }
    json_remove(c, "Modem_Line_2_");
    json_remove(c, "FAX_V21_Detect_Enable_2_");
    json_remove(c, "FAX_Enable_T38_2_");
    CHECK(!ata_sipura_adjust(w, 2, SIPURA_PAP2T, c, &missing) && !missing && w->len == 20 &&
          !strcmp(json_get_str(w, "Jitter_Buffer_Adjustment_2_", ""), "disable"));
    json_free(w);
    w = ata_wanted(2, "10.0.0.5", -6, "900");
    CHECK(!ata_sipura_adjust(w, 2, SIPURA_2102, c, &missing) && missing && !strcmp(missing, "FAX Enable T38"));
    json_free(w);
    json_free(c);
    w = ata_wanted(2, "10.0.0.5", -6, "900");
    c = json_new(JSON_OBJ);
    for (k = 0; k < w->len; k++)
        json_set_str(c, w->keys[k], "x");
    json_remove(c, "Modem_Line_2_");
    json_remove(c, "FAX_V21_Detect_Enable_2_");
    ata_sipura_adjust(w, 2, SIPURA_2102, c, &missing);
    g = ata_guide("Linksys SPA2102", 2, "10.0.0.5", -6, "900");
    for (i = 0; g && i < g->len; i++) {
        const json *set = json_get(&g->items[i], "set");
        for (j = 0; set && j < set->len; j++) {
            const char *v = json_get_str(&set->items[j], "value", "");
            char key[64], *q;
            snprintf(key, sizeof key, "%s", json_get_str(&set->items[j], "name", ""));
            for (q = key; *q; q++)
                if (*q == ' ')
                    *q = '_';
            if (!json_get(w, key))
                strcat(key, "_2_");
            if (json_get(w, key)) {
                char low[64];
                seen++;
                snprintf(low, sizeof low, "%s", json_get_str(w, key, ""));
                if (!strcmp(low, "Yes") || !strcmp(low, "No"))
                    low[0] = (char)(low[0] + 32);
                CHECK(!strcmp(low, v));
            }
        }
    }
    CHECK(seen == w->len);
    json_free(g);
    json_free(w);
    json_free(c);
    g = ata_guide("OBIHAI/OBi200-3.2.2", 1, "10.0.0.5", -3, "270+750||150nF");
    CHECK(g && g->len >= 5);
    json_free(g);

    /* the login (the digest itself is checked end to end by test_gui.py) */
    CHECK(!ata_web_auth("Basic realm=\"x\"", "admin", "secret", "GET", "/", out, sizeof out) &&
          !strcmp(out, "Basic YWRtaW46c2VjcmV0"));
    CHECK(!ata_web_auth(digest, "admin", "s", "GET", "/admin/advanced", out, sizeof out) &&
          strstr(out, "Digest username=\"admin\", realm=\"spa\", nonce=\"n1\", uri=\"/admin/advanced\"") &&
          strstr(out, "opaque=\"o\"") && strstr(out, "qop=auth, nc=00000001"));
    CHECK(ata_web_auth("Digest realm=\"spa\"", "a", "b", "GET", "/", out, sizeof out) < 0);
    CHECK(ata_web_auth("Negotiate", "a", "b", "GET", "/", out, sizeof out) < 0);
    CHECK(ata_web_auth(digest, "a", "b", "GET", "/", out, 40) < 0);
}

static void test_obi(void)
{
    static const char page[] =
        "<?xml version=\"1.0\"?><model><object name=\"G711U Codec\"><pagetitle>x</pagetitle>"
        "<parameter name=\"Enable\" access=\"readOnly\"><value hash=\"a1\" default=\"x\"></value></parameter>"
        "<parameter name=\"Enable\" access=\"readWrite\"><syntax><string><enumeration value=\"SP1 Service\"/></string>"
        "</syntax><value hash=\"a2\" type=\"list\" default=\"5\" current=\"a &lt;&gt; b\"></value></parameter>"
        "<parameter name=\"Bad\"><value hash=\"zz&amp;\" default=\"1\"/></parameter></object></model>";
    char m[64], why[300], cut[sizeof page];
    const char *missing;
    json *c = json_new(JSON_OBJ);
    size_t k;
    CHECK(ata_obi_model_of("OBIHAI/OBi202-3.2.2.8680EX", m, sizeof m) == 2 && !strcmp(m, "Obihai OBi202"));
    CHECK(ata_obi_model_of("OBIHAI/OBi200-3.2.2", m, sizeof m) == 1 && ata_obi_model_of("OBi110", m, sizeof m) == 0);
    CHECK(ata_obi_model_of("Cisco/SPA112", m, sizeof m) == -1 && ata_obi_model_of("ob", m, sizeof m) == -1);
    CHECK(ata_obi_uptime(" 2 Days 17:07:14    (4)") == 2 * 86400 + 17 * 3600 + 7 * 60 + 14);
    CHECK(ata_obi_uptime("0 days 1:02:03") == 3723 && ata_obi_uptime("1:02:03") == 3723 && ata_obi_uptime("x") == -1);
    CHECK(ata_obi_parse(c, "P_", page, sizeof page - 1) == 2 && !json_get(c, "P_/Bad"));
    CHECK(!strcmp(json_get_str(json_get(c, "P_/Enable"), "h", ""), "a2") &&
          !strcmp(json_get_str(json_get(c, "P_/Enable"), "v", ""), "a <> b") &&
          !strcmp(json_get_str(json_get(c, "P_/G711U/Enable"), "h", ""), "a1"));
    CHECK(!ata_obi_wanted(1, "10.0.0.5", 0, "600", c, &missing) && missing);
    CHECK(!ata_obi_provider_use(c, "10.0.0.5", why, sizeof why));
    json_free(c);
    for (k = 0; k < sizeof page; k++) {        /* cut off anywhere */
        memcpy(cut, page, k);
        c = json_new(JSON_OBJ);
        CHECK(ata_obi_parse(c, "P_", cut, k) >= 0);
        json_free(c);
    }
}

int main(void)
{
    test_hash();
    test_uptime();
    test_profile();
    test_wanted_check();
    test_parse();
    test_provider();
    test_gs();
    test_guide();
    test_sipura();
    test_obi();
    printf("test_ata: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
