#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Checks src/services/feeds.c against dreamdial_games.py / dreamdial_gui.py: every
parser gets the same input in both languages and the JSON must match.

Usage: python3 -I tests/feeds_crosscheck.py build/feeds_tool [LIVE_DIR]

LIVE_DIR (optional, default build/feeds-live) holds copies of the real feeds
(dcnow.html, users.json, sylverant.html, events.ics) if you fetched them; they
are never committed (other players' names). Made-up inputs always run.

The C side reads time zones from the feed's own VTIMEZONE blocks (Google's
feed always has them); made-up calendars get the real ones added."""
import datetime as dt
import html
import json
import os
import random
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "archive", "python-app"))
import dreamdial_games as G  # noqa: E402

TOOL = os.path.abspath(sys.argv[1])
LIVE = sys.argv[2] if len(sys.argv) > 2 else os.path.join("build", "feeds-live")
GAMES_JSON = os.path.join(HERE, "..", "..", "dreamdial", "games.json")
UTC = dt.timezone.utc
WORK = tempfile.mkdtemp(prefix="feeds-cross-")
compared = failed = 0


def tool(*args, data=None):
    args = list(args)
    if data is not None:
        path = os.path.join(WORK, "in")
        with open(path, "wb") as f:
            f.write(data if isinstance(data, bytes) else data.encode("utf-8"))
        args.insert(1, path)
    r = subprocess.run([TOOL] + args, capture_output=True)
    if r.returncode != 0 or r.stderr.strip():
        raise RuntimeError("feeds_tool %s: %s %s" % (args[0], r.returncode, r.stderr.decode(errors="replace")[:2000]))
    return json.loads(r.stdout)


def same(what, c, p):
    global compared, failed
    compared += 1
    p = json.loads(json.dumps(p))
    if c != p:
        failed += 1
        if failed <= 25:
            print("MISMATCH %s\n  C: %s\n  P: %s" % (what, json.dumps(c)[:1500], json.dumps(p)[:1500]))


def write(name, data):
    path = os.path.join(WORK, name)
    with open(path, "wb") as f:
        f.write(data if isinstance(data, bytes) else data.encode("utf-8"))
    return path


rnd = random.Random(56)

# ---------------------------------------------------------------- text
UNESC = ["&amp;", "&ampx;", "&amp", "&AMP", "&#39;", "&#x27;", "&#X27", "&#x;", "&#;", "&#", "&#0;", "&#128;", "&#150",
         "&#xD800;", "&#1114112;", "&#99999999999999999999;", "&#x110000;", "&#11;", "&#x1F600;", "&notit;", "&notin;",
         "&not", "&a;", "& b", "&#65", "&lt", "&lt;3", "&Eacute", "&eacute;x", "&" + "a" * 40 + ";", "&\r;", "&\rlt;",
         "a&&lt;b", "&;", "&#x41;&#65;&#0065", "caf&eacute; &amp;&amp; &nbsp;", "&Ccedil&ccedil;", "&frac12;&frac12",
         "\u00e9&amp;\u3000", "&ltx", "&lt\u00e9", "&gt;&GT;&Gt;", "plain text"]
ALPHA = ["&", "#", "x", "X", ";", "a", "m", "p", "l", "t", "1", "2", "9", "F", " ", "\n", "\u00e9", "<", "n", "o"]
for _ in range(400):
    UNESC.append("".join(rnd.choice(ALPHA) for _ in range(rnd.randrange(1, 14))))
for s in UNESC:
    same("unescape %r" % s, tool("unescape", data=s), html.unescape(s))

for _ in range(300):        # bytes off the network: Python's decode("utf-8", "replace")
    b = bytes(rnd.choice([0x41, 0x80, 0xBF, 0xC0, 0xC2, 0xE0, 0xED, 0xEF, 0xF0, 0xF4, 0xF5, 0xFF, 0xA0, 0x9F, 0x90, 0x8F])
              for _ in range(rnd.randrange(1, 10)))
    same("utf8 %r" % b, tool("unescape", data=b), b.decode("utf-8", "replace"))

for s in ["ChuChu Rocket!", "Sonic & Knuckles", "Phantasy Star Online Ver. 2", "\u0130stanbul", "\u212Aelvin",
          "Caf\u00e9", "", "  Mixed CASE 123 "]:
    same("norm %r" % s, tool("norm", data=s), G.norm(s))
for s in ["us", "US", " gb ", "u", "usa", "\U0001F1FA\U0001F1F8", "1a", "", "  ", "\u00e9"]:
    same("flag %r" % s, tool("flag", data=s), G.flag_emoji(s))
for s in G.LEVELS + ["addict", "Frickin Jedi", "nobody", ""]:
    same("rank %r" % s, tool("rank", data=s), G.level_rank(s))
MINS = ["Last seen 3 days, 4 hours ago", "Last seen 1\u00a0minute ago", "Last seen just now", "Online now",
        "Last seen an hour ago", "Last seen a day ago", "Last seen one week ago", "Last seen 30 seconds ago",
        "Last seen 2 months, 1 year ago", "Last seen ages ago", "seen ann hour", "banana 3 days", "an\u00a0hour",
        "Last seen 10\u2002minutes ago", "a  day", "a\tminute", "12345678901 years", ""]
for s in MINS:
    c = tool("minutes", data=s)
    p = G.minutes_ago(s)
    same("minutes %r" % s, c, p)

# ---------------------------------------------------------- Sylverant
SYL = ["Iselia 0 hunters online 0 teams active", "<b>Altimira</b><br>&nbsp;1 hunter online<br>1 team active",
       "XAltimira 2 hunters online 1 team active Total Hunters Online: 7",
       "<script>Fake 9 hunters online 9 teams active</script>Real 1 hunter online 1 team active",
       "<script>never closed Ship 3 hunters online 1 team active", "Total Hunters Online: x Total Hunters Online: 4",
       "Pioneer 2 hunters online 3 teams active\u00e9Ragol 1 hunter online 0 teams active", ""]
if os.path.exists(os.path.join(LIVE, "sylverant.html")):
    SYL.append(open(os.path.join(LIVE, "sylverant.html"), encoding="utf-8", errors="replace").read())


def py_sylverant(page):
    import re
    text = re.sub(r"\s+", " ", html.unescape(re.sub(r"<[^>]+>", " ", re.sub(r"<script.*?</script>", "", page, flags=re.S))))
    ships = [[m.group(1), int(m.group(2)), int(m.group(3))] for m in
             re.finditer(r"([A-Z][A-Za-z]+) (\d+) hunters? online (\d+) teams? active", text)]
    total = re.search(r"Total Hunters Online: (\d+)", text)
    return {"total": int(total.group(1)) if total else sum(h for _, h, _ in ships), "ships": ships}


for s in SYL:
    same("sylverant %r" % s[:60], tool("sylverant", data=s), py_sylverant(s))

# ---------------------------------------------------------- Dreamcast Now page
CARD = '''<div id="player-list-online"><div class="player-card group y"><h3>On Line</h3><span class="font-medium text-white">Playing <b>Quake</b></span>
<img src="/static/img/games/covers/US/Q3.jpg" alt="Quake III" /></div></div>
<div id="player-list-offline"><div class="player-card group x">
<img src="//www.gravatar.com/avatar/abc/" alt="" class="h-14" />
<h3 class="truncate">Sqigley &amp; co</h3>
                <span class="shrink-0">us</span>
<p class="player-card__level truncate">
    Frickin&#x27; Jedi!
</p>
<p>Last seen 2 hours, 5 minutes ago</p>
<img src="/static/img/games/covers/US/SRALLY2.jpg" alt="Sega Rally 2" title="Sega Rally 2" />
<img src="/static/img/games/covers/US/SRALLY2.jpg" alt="Sega Rally 2" title="Sega Rally 2" />
<img src="/static/img/games/covers/US/AFO.jpg"
     alt="Alien Front &amp; Online" title="Alien Front Online" />
<img src="/static/img/games/covers/JP/NOALT.jpg" />
</div><div class="player-card group z"><h3>No Seen</h3></div>
<div class="player-card group z"><h3 class="a">Odd <i>tag</i></h3></h3><span>gb</span><p>Last seen 30 seconds ago</p>
<img src="/x/gravatar.png" /></div></div>'''
PAGES = [CARD, "", "<div id=\"player-list-offline\">nothing", CARD.replace("</h3>", "")]
if os.path.exists(os.path.join(LIVE, "dcnow.html")):
    PAGES.append(open(os.path.join(LIVE, "dcnow.html"), encoding="utf-8", errors="replace").read())
for i, page in enumerate(PAGES):
    for sec in ("online", "offline"):
        same("cards %d %s" % (i, sec), tool("cards", data=page) if False else tool("cards", write("p.html", page), sec),
             G.page_cards(page, sec))
    same("names %d" % i, tool("names", data=page), G.dcnow_names(page))
    same("players %d" % i, tool("players", data=page), G.page_players(page))

# ---------------------------------------------------------- descriptions
ABOUT = ['<a href="https://www.google.com/url?q=https%3A%2F%2Fexample.com%2Fa%3Fb%3D1&amp;sa=D">Example</a> and more',
         '<A HREF=\'https://example.com/\'>https://example.com</a>', '<a href="mailto:x@y">mail me</a>',
         '<a class="q" href="http://a.b/c" title="t">  </a><br>Line two<br/>three<br />four</p><p>five</div>',
         'Bare https://dreamcast.online/now). and http://x.y/z, end', "Tabs\t\t and  spaces\n\n\n\nmore\n \n x",
         '<a href="https://ex.com/1">one</a><a href="https://ex.com/1">again</a>', "&nbsp;nbsp&nbsp;",
         '<a\nhref="https://nl.example/">nl</a>', '<a href=https://unquoted.example/>u</a>',
         '<a href="https://www.google.com/url;p?q=https://inner.example/&q=second">g</a>', "<b>bold</b> <>",
         '<a href="https://a.example/" x href="https://b.example/">last href</a>', "", "\u00a0\n\u2003\nx"]
if os.path.exists(os.path.join(LIVE, "events.ics")):
    ics = open(os.path.join(LIVE, "events.ics"), encoding="utf-8", errors="replace").read()
    for d in set(G._unescape(v) for n, _, v in G._props(ics) if n == "DESCRIPTION"):
        ABOUT.append(d)
for s in ABOUT:
    t, links = G.clean_about(s)
    same("about %r" % s[:60], tool("about", data=s), {"about": t, "links": links})

# ---------------------------------------------------------- the calendar
ZONES = ""
if os.path.exists(os.path.join(LIVE, "events.ics")):
    live = open(os.path.join(LIVE, "events.ics"), encoding="utf-8", errors="replace").read()
    import re
    ZONES = "".join(re.findall(r"BEGIN:VTIMEZONE.*?END:VTIMEZONE\r?\n", live, re.S))
else:
    ZONES = ("BEGIN:VTIMEZONE\nTZID:America/New_York\nBEGIN:DAYLIGHT\nTZOFFSETFROM:-0500\nTZOFFSETTO:-0400\n"
             "DTSTART:19700308T020000\nRRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=2SU\nEND:DAYLIGHT\nBEGIN:STANDARD\n"
             "TZOFFSETFROM:-0400\nTZOFFSETTO:-0500\nDTSTART:19701101T020000\nRRULE:FREQ=YEARLY;BYMONTH=11;BYDAY=1SU\n"
             "END:STANDARD\nEND:VTIMEZONE\nBEGIN:VTIMEZONE\nTZID:Europe/London\nBEGIN:DAYLIGHT\nTZOFFSETFROM:+0000\n"
             "TZOFFSETTO:+0100\nDTSTART:19700329T010000\nRRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=-1SU\nEND:DAYLIGHT\n"
             "BEGIN:STANDARD\nTZOFFSETFROM:+0100\nTZOFFSETTO:+0000\nDTSTART:19701025T020000\n"
             "RRULE:FREQ=YEARLY;BYMONTH=10;BYDAY=-1SU\nEND:STANDARD\nEND:VTIMEZONE\n")
sys.path.insert(0, os.path.join(HERE, "..", "..", "tests"))
import test_dreamdial_games as T  # noqa: E402
EXTRA = """BEGIN:VEVENT
DTSTART;TZID=America/New_York:20260301T013000
DTEND;TZID=America/New_York:20260301T033000
RRULE:FREQ=DAILY;COUNT=20
UID:dst@x
SUMMARY:  Daily over the DST change \\; ok
END:VEVENT
BEGIN:VEVENT
DTSTART;TZID=Europe/London:20261020T013000
RRULE:FREQ=WEEKLY;BYDAY=SU,TU,MO,MO;WKST=SU;UNTIL=20261115
UID:until@x
SUMMARY:Until a date
LOCATION:  Online\\, somewhere
END:VEVENT
BEGIN:VEVENT
DTSTART;TZID="Europe/London":20261101T020000
DTEND;TZID=Europe/London:20261101T030000
RRULE:FREQ=MONTHLY
UID:monthly@x
SUMMARY:Monthly (only the first)
END:VEVENT
BEGIN:VEVENT
DTSTART;TZID=Nowhere/Zone:20261105T120000
DTEND:20261105T150000Z
UID:mixed@x
SUMMARY:Unknown zone + UTC end
DESCRIPTION:<a href="https://ex.com">ex</a> Sega Rally 2 Championship tonight
END:VEVENT
BEGIN:VEVENT
DTSTART;X-A=1;X-B="a:b;c":20261106T120000Z
UID:quoted@x
SUMMARY:Quoted param
END:VEVENT
BEGIN:VEVENT
DTSTART:20261108T120000Z
DTEND:20261108T130000Z
RRULE:FREQ=WEEKLY;COUNT=0
UID:count0@x
SUMMARY:Never
END:VEVENT
BEGIN:VEVENT
DTSTART:20261109T120000Z
RRULE:FREQ=WEEKLY;INTERVAL=2;UNTIL=20261201T120000
EXDATE:20261123T120000Z,20261207T120000Z
UID:ex@x
SUMMARY:Game Night: ChuChu Rocket!
END:VEVENT
BEGIN:VEVENT
UID:nostart@x
SUMMARY:No start
END:VEVENT
"""
BASE = T.ICS.replace("\r\n", "\n")
CALS = {"tests": BASE.replace("BEGIN:VCALENDAR\n", "BEGIN:VCALENDAR\n" + ZONES),
        "extra": "BEGIN:VCALENDAR\n" + ZONES + EXTRA + "END:VCALENDAR\n"}
CALS["crlf"] = CALS["extra"].replace("\n", "\r\n")
CALS["bad"] = CALS["extra"].replace("20261106T120000Z", "2026-11-06")
CALS["bad2"] = CALS["extra"].replace("COUNT=0", "COUNT=x")
if os.path.exists(os.path.join(LIVE, "events.ics")):
    CALS["live"] = open(os.path.join(LIVE, "events.ics"), encoding="utf-8", errors="replace").read()
GAMES = G.load_games(GAMES_JSON)["games"]
WINDOWS = [(dt.datetime(2026, 10, 25, tzinfo=UTC), dt.datetime(2026, 12, 26, tzinfo=UTC)),
           (dt.datetime(2026, 2, 25, tzinfo=UTC), dt.datetime(2026, 4, 1, tzinfo=UTC)),
           (dt.datetime(2026, 12, 16, 9, 30, tzinfo=UTC), dt.datetime(2027, 1, 6, 9, 30, tzinfo=UTC)),
           (dt.datetime(2025, 3, 20, tzinfo=UTC), dt.datetime(2025, 5, 20, tzinfo=UTC)),
           (dt.datetime(2026, 10, 20, tzinfo=UTC), dt.datetime(2026, 11, 5, tzinfo=UTC))]
for name, cal in CALS.items():
    path = write("cal.ics", cal)
    for a, b in WINDOWS:
        try:
            p = G.parse_events(cal, a, b)
            for e in p:
                e["game"] = G.event_game(e["title"], GAMES, e["about"])
        except ValueError:
            p = "error"
        c = tool("events", path, a.isoformat(), b.isoformat(), GAMES_JSON)
        if isinstance(c, dict) and "error" in c:
            c = "error"
        print("  events", name, a.date(), "->", p if p == "error" else len(p)) if os.environ.get("SHOWEV") else None
        same("events %s %s..%s" % (name, a.date(), b.date()), c, p)

# ---------------------------------------------------------- games + popularity
USERS = {"users": [
    {"username": "Alice", "current_game": "SRALLY2", "current_game_display": "Sega Rally 2",
     "recent_games": [{"id": "AFO", "description": "Alien Front Online"}, {"id": "SRALLY2", "description": "Rally"},
                      {"id": "NEWGAME", "description": "A Brand New Game"}, "junk", {"description": "no id"}]},
    {"username": "", "current_game": "Q3"}, {"current_game": "OPENMENU"},
    {"username": "Bob", "recent_games": [{"id": "Q3"}]}]}
HIST = {"days": {"2026-11-01": {"Q3": ["Old"]}, "2026-12-01": {"SRALLY2": ["Carol", "Alice"], "XTREME": ["Zed"]},
                 "2026-12-16": {"AFO": ["sqigley & co"]}}, "since": "2026-11-01"}
NOW = dt.datetime(2026, 12, 17, 8, 15, 0)
users_path = write("users.json", json.dumps(USERS))
empty_users = write("users0.json", json.dumps({"users": []}))
for i, page in enumerate(PAGES):
    for up, uj in ((users_path, USERS), (empty_users, {"users": []})):
        for hist in (HIST, {}):
            page_path = write("page.html", page)
            hist_path = write("hist.json", json.dumps(hist))
            c = tool("games", GAMES_JSON, page_path, up, hist_path, NOW.isoformat())
            data = G.load_games(GAMES_JSON)
            online = uj["users"]
            offline = G.page_players(page)
            h = G.record_history(json.loads(json.dumps(hist)), online, offline, NOW)
            pop = G.popularity(online, offline, h, NOW.date())
            rows = G.games_with_popularity(data["games"], pop, G.dcnow_names(page))
            known = len(data["games"])
            key = lambda r: r["id"]
            c_rows = c["rows"][:known] + sorted(c["rows"][known:], key=key)
            p_rows = rows[:known] + sorted(rows[known:], key=key)
            what = "page %d users %d hist %d" % (i, len(online), len(hist))
            same("history " + what, c["history"], h)
            same("popularity " + what, c["pop"], pop)
            same("rows " + what, c_rows, p_rows)
            same("activity " + what, tool("activity", hist_path, NOW.isoformat()),
                 G.player_activity(hist, NOW.date()))

for s in ["2026-12-17T05:00:00.000Z", "2026-12-17T05:00:00+05:30", "2026-12-17", "2026-12-17 05:00", "2026-12-17T05",
          "2026-02-30", "garbage", "2026-12-17T05:00:00-0400"]:
    try:
        d = dt.datetime.fromisoformat(s.replace("Z", "+00:00"))
        d = d if d.tzinfo else d.replace(tzinfo=UTC)
        p = int(d.timestamp())
    except ValueError:
        p = None
    same("iso %r" % s, tool("iso", s), p)

# ---------------------------------------------------------- "My play" (playtime_summary)
import hashlib  # noqa: E402
import time  # noqa: E402
import urllib.parse  # noqa: E402

PLAY_GAMES = [("Phantasy Star Online (Sylverant)", "PSO"), ("Quake III Arena", "Q3"), ("ChuChu Rocket!", ""),
              ("", ""), ("Sega Rally 2", "SRALLY2"), ("4x4 Evolution", ""), ("Q3 by name", "Q3")]
SPEEDS = ["", "44000", " 31200 bps", "abc", "  52000", "\t26400"]
for zone in ("America/Toronto", "Asia/Kolkata", "UTC", "Australia/Lord_Howe"):
    os.environ["TZ"] = zone
    time.tzset()
    for trial in range(12):
        now = dt.datetime(2026, 11, 2, 1, 30).timestamp() + rnd.randint(-400, 400) * 86400 + rnd.randint(0, 86399)
        sessions = []
        for k in range(rnd.choice([0, 1, 5, 40, 300])):
            start = int(now) - rnd.randint(-2, 420) * 86400 - rnd.randint(0, 86399)
            if rnd.random() < 0.3:      # streaks of days in a row
                start = int(now) - rnd.randint(0, 6) * 86400 - rnd.randint(0, 3600)
            game, gid = rnd.choice(PLAY_GAMES)
            sessions.append({"start": start, "end": start + rnd.choice([0, 29, 59, 60, 61, 600, 3600, 20000]),
                             "game": game, "gid": gid, "speed": rnd.choice(SPEEDS),
                             "how": rnd.choice(["", "ended", "dropped"])})
        path = write("sessions.json", json.dumps(sessions))
        same("playtime %s %d (%d sessions)" % (zone, trial, len(sessions)), tool("playtime", path, repr(now)),
             G.playtime_summary(sessions, now=now))
del os.environ["TZ"]
time.tzset()

# ---------------------------------------------------------- Dreamcast Now profile helpers
for e in ["  Me@Example.COM ", "a@b.c", "", "x+y@mail.example\n", "UPPER@CASE.ORG"]:
    same("emailhash %r" % e, tool("emailhash", data=e), hashlib.md5(e.strip().lower().encode()).hexdigest())
for t in ["plain", "with space", "a&b=c", "caf\u00e9 \u2603", "~_.-", "%/?#+", ""]:
    same("urlencode %r" % t, tool("urlencode", data=t), urllib.parse.quote_plus(t))


def py_id_from_mac(mac):        # dreamdial_gui.id_from_mac
    mac = re.sub(r"[^0-9A-Fa-f]", "", mac).upper()
    return hashlib.sha256(":".join(mac[i:i + 2] for i in range(0, 12, 2)).encode()).hexdigest()


import re  # noqa: E402
for m in ["aa:bb:cc:dd:ee:ff", "AA-BB-CC-DD-EE-FF", "aabbccddeeff", "aa:bbcc-dd:eeff"]:
    same("macid %s" % m, tool("macid", m), py_id_from_mac(m))

# ---------------------------------------------------------- Dreamcast Live's games list (C only)
ICON = '<img src="https://dreamcastlive.net/wp-content/uploads/2023/03/%s.png" alt="">'
COVER = '<img src="https://dreamcastlive.net/wp-content/uploads/c.jpg">'
def mp_row(name, players, net, feat, icon, host):     # Multiplayer / BBA tables: 8 cells
    return ("<tr><td>%s</td><td><a href=\"/x/\">%s</a></td><td>%s</td><td>%s</td><td>%s</td><td>%s</td>"
            "<td>%s</td><td>%s</td></tr>" % (COVER, name, players, net, feat, ICON % "us-flag-rnd", ICON % icon, host))
def of_row(name, net, feat, icon, host):              # Online Features table: 7 cells
    return ("<tr><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td></tr>"
            % (COVER, name, net, feat, ICON % "jp-flag-rnd", ICON % icon, host))
page = ("<table><thead><tr><th>Game</th><th></th><th>Players</th></tr></thead><tbody>"
        + mp_row("4&#215;4 Evolution", "4", "Modem", "Multiplayer, DLC", "online-icon", "Dreamcast-Talk")
        + mp_row("Net Versus: Hanafudu", "2", "Modem", "Multiplayer", "offline-icon", "N/A")
        + mp_row("Brand New Game", "8", "Modem, BBA", "Multiplayer", "wip-icon", "<a href=\"/s\">Someone</a>")
        + "</tbody></table><table><tbody>"
        + mp_row("4&#215;4 Evolution", "4", "BBA", "Multiplayer", "online-icon", "Dreamcast-Talk")  # BBA tab repeat
        + of_row("Sonic Adventure", "Modem", "Leaderboards, DLC", "online-icon", "DreamPipe")
        + "<tr><td>no status here</td><td>x</td><td>x</td><td>x</td><td>x</td><td>x</td><td>x</td></tr>"
        + "</tbody></table>")
ours = {"updated": "2026-12-01", "games": [
    {"id": "FOURXFOUR", "name": "4x4 Evolution", "status": "offline", "host": "old", "genre": "Racing"},
    {"id": "hanafuda", "name": "Net Versus: Hanafuda", "status": "online", "aka": ["Net Versus: Hanafudu"]},
    {"id": "SONIC", "name": "Sonic Adventure", "status": "offline"},
    {"id": "only-ours", "name": "Only In Our List", "status": "offline"}]}
r = tool("dcl", write("dcl.html", page), write("dcl-games.json", json.dumps(ours)))
same("dcl rows", [[x["name"], x["status"], x.get("players"), x["net"], x["host"]] for x in r["rows"]],
     [["4\u00d74 Evolution", "online", 4, "Modem", "Dreamcast-Talk"], ["Net Versus: Hanafudu", "offline", 2, "Modem", "N/A"],
      ["Brand New Game", "wip", 8, "Modem, BBA", "Someone"], ["Sonic Adventure", "online", None, "Modem", "DreamPipe"]])
g = {x["id"]: x for x in r["games"]}
same("dcl merged", [r["added"], g["FOURXFOUR"]["status"], g["FOURXFOUR"]["host"], g["FOURXFOUR"]["genre"],
                    g["hanafuda"]["status"], g["SONIC"]["status"], g["only-ours"]["status"]],
     [1, "online", "Dreamcast-Talk", "Racing", "offline", "online", "offline"])
same("dcl new game", {k: g["dcl-brandnewgame"][k] for k in ("name", "status", "players", "dcnow", "aka")},
     {"name": "Brand New Game", "status": "wip", "players": 8, "dcnow": [], "aka": []})

print("feeds_crosscheck: %d comparisons, %d mismatched" % (compared, failed))
sys.exit(1 if failed else 0)
