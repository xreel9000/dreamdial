# SPDX-License-Identifier: MPL-2.0
"""Games list, popularity from Dreamcast Now, and the online events calendar.

Pure functions (no network) so they can be tested: the GUI fetches the pages and
hands their text in here.
"""
import datetime as dt
import html
import json
import os
import re

try:
    from zoneinfo import ZoneInfo
except ImportError:          # Python < 3.9
    ZoneInfo = None

UTC = dt.timezone.utc
# The "Online Events" calendar shown on dreamcastlive.net (public Google Calendar).
EVENTS_ICS = ("https://calendar.google.com/calendar/ical/"
              "otql30vgu6m49o9a37133broio%40group.calendar.google.com/public/basic.ics")
COVER_URL = "https://dreamcast.online/static/img/games/covers/US/%s.jpg"


# --------------------------------------------------------------------------- #
# Games list
# --------------------------------------------------------------------------- #

def norm(name):
    """'ChuChu Rocket!' -> 'chuchurocket'; used to match names between sources."""
    return re.sub(r"[^a-z0-9]", "", (name or "").lower().replace("&", "and"))


def load_games(*paths):
    """The first readable games.json among paths (user copy first, then the shipped one)."""
    for p in paths:
        if p and os.path.isfile(p):
            try:
                with open(p, encoding="utf-8") as f:
                    data = json.load(f)
                games = data.get("games", [])
                for g in games:
                    g.setdefault("dcnow", [g["id"]] if g["id"].isupper() else [])
                    g.setdefault("aka", [])
                    g.setdefault("status", "online")
                return {"updated": data.get("updated", ""), "games": games}
            except (OSError, ValueError, KeyError, AttributeError):
                continue
    return {"updated": "", "games": []}


# --------------------------------------------------------------------------- #
# Popularity from Dreamcast Now
# --------------------------------------------------------------------------- #

_UNITS = {"second": 1 / 60, "minute": 1, "hour": 60, "day": 1440, "week": 10080,
          "month": 43200, "year": 525600}


def minutes_ago(text):
    """'Last seen 3 days, 4 hours ago' / '0\xa0minutes' -> 4560 / 0. None if unreadable."""
    t = (text or "").replace("\xa0", " ").lower()
    if "just now" in t or "online" in t:
        return 0
    parts = re.findall(r"(\d+|an?|one)\s+(second|minute|hour|day|week|month|year)", t)
    if not parts:
        return None
    return sum((1 if n in ("a", "an", "one") else int(n)) * _UNITS[u] for n, u in parts)


def page_players(page):
    """Offline player cards on dreamcast.online/now: [{'name', 'seen_min', 'games': [ids]}].
    games = the last game first, then the 'Recent' covers."""
    return [{"name": c["name"], "seen_min": c["seen_min"], "games": [r["id"] for r in c["recent"]]}
            for c in page_cards(page, "offline")]


def popularity(online_users, offline_players, history=None, today=None):
    """{dcnow_id: {'now', 'day', 'week', 'month', 'name'}}: players in the game right
    now, and distinct players who had it among their recent games and were seen
    within a day / a week (the Dreamcast Now page only lists the last week or so).
    month = week plus players our own history saw in the last 30 days."""
    sets, names = {}, {}

    def add(gid, kind, player, name=""):
        sets.setdefault(gid, {"now": set(), "day": set(), "week": set()})[kind].add(player)
        if name and not names.get(gid):
            names[gid] = name

    for i, u in enumerate(online_users):
        who = u.get("username") or "#%d" % i
        gid = u.get("current_game")
        recent = [g.get("id") for g in u.get("recent_games") or [] if isinstance(g, dict) and g.get("id")]
        desc = {g.get("id"): g.get("description", "") for g in u.get("recent_games") or [] if isinstance(g, dict)}
        if gid:
            add(gid, "now", who, u.get("current_game_display", ""))
        for r in dict.fromkeys(([gid] if gid else []) + recent):
            add(r, "day", who, desc.get(r, ""))
            add(r, "week", who)
    for i, pl in enumerate(offline_players):
        m = pl.get("seen_min")
        if m is None or m > 7 * 1440:
            continue
        who = pl.get("name") or "~%d" % i
        for gid in pl.get("games", []):
            add(gid, "week", who)
            if m <= 1440:
                add(gid, "day", who)
    month = history_players(history, today, 30) if history else {}
    pop = {}
    for gid in set(sets) | set(month):
        s = sets.get(gid, {"now": set(), "day": set(), "week": set()})
        pop[gid] = {"now": len(s["now"]), "day": len(s["day"]), "week": len(s["week"]),
                    "month": len(s["week"] | month.get(gid, set())), "name": names.get(gid, "")}
    return pop


def record_history(history, online_users, offline_players, now):
    """Remember who played what on which day, so we can count a month later
    (Dreamcast Now only shows a week). Offline players count for their last game
    on the day they were last seen; online ones for their current game today.
    history = {'days': {'YYYY-MM-DD': {game_id: [players]}}}; keeps 35 days."""
    days = (history or {}).get("days", {})

    def put(day, gid, who):
        lst = days.setdefault(day.isoformat(), {}).setdefault(gid, [])
        if who not in lst:
            lst.append(who)

    for u in online_users:
        if u.get("current_game") and u.get("username"):
            put(now.date(), u["current_game"], u["username"])
    for pl in offline_players:
        if pl.get("seen_min") is not None and pl.get("games") and pl.get("name"):
            put((now - dt.timedelta(minutes=pl["seen_min"])).date(), pl["games"][0], pl["name"])
    cut = (now.date() - dt.timedelta(days=35)).isoformat()
    days = {d: v for d, v in days.items() if d >= cut}
    return {"days": days, "since": min(days) if days else now.date().isoformat()}


def history_players(history, today, n_days):
    """{game_id: {players}} seen in the last n_days of the history."""
    today = today or dt.date.today()
    cut = (today - dt.timedelta(days=n_days - 1)).isoformat()
    out = {}
    for day, games in (history or {}).get("days", {}).items():
        if day >= cut:
            for gid, players in games.items():
                out.setdefault(gid, set()).update(players)
    return out


def games_with_popularity(games, pop, names=None):
    """Our games list with now/day/week added. Games Dreamcast Now knows that
    our list doesn't get appended (they're evidently online)."""
    names = names or {}
    seen = set()
    out = []
    for g in games:
        row = dict(g, now=0, day=0, week=0, month=0)
        for gid in g.get("dcnow", []):
            if gid in pop:
                seen.add(gid)
                for k in ("now", "day", "week", "month"):
                    row[k] += pop[gid].get(k, 0)
        row["cover"] = COVER_URL % g["dcnow"][0] if g.get("dcnow") else ""
        out.append(row)
    by_name = {norm(n): row for row in out for n in [row["name"]] + row.get("aka", [])}
    for gid, p in pop.items():
        if gid in seen:
            continue
        label = p.get("name") or names.get(gid) or gid
        row = by_name.get(norm(label))
        if row is not None:           # known game under another Dreamcast Now ID
            for k in ("now", "day", "week", "month"):
                row[k] += p.get(k, 0)
            if not row["cover"]:
                row["cover"] = COVER_URL % gid
            continue
        if gid in ("OPENMENU", "DCPLAYA"):   # menus/players, not online games
            continue
        out.append({"id": gid, "name": label, "status": "online", "dcnow": [gid], "aka": [],
                    "net": "", "features": "", "host": "", "note": "Seen on Dreamcast Now; not in our list yet.",
                    "now": p["now"], "day": p["day"], "week": p["week"], "month": p.get("month", p["week"]), "cover": COVER_URL % gid})
    return out


def dcnow_names(page):
    """{id: display name} from the cover images on the Dreamcast Now page."""
    return {gid: html.unescape(alt) for gid, alt in
            re.findall(r'/covers/[A-Z]{2}/([A-Za-z0-9_\-]+)\.jpg" alt="([^"]*)"', page)}


# --------------------------------------------------------------------------- #
# iCalendar (just what Google's public feed uses)
# --------------------------------------------------------------------------- #

_DAYS = {"MO": 0, "TU": 1, "WE": 2, "TH": 3, "FR": 4, "SA": 5, "SU": 6}


def _unescape(v):
    return re.sub(r"\\([\\;,nN])", lambda m: "\n" if m.group(1) in "nN" else m.group(1), v)


def _props(block):
    """[(NAME, {param: value}, value)] with folded lines joined."""
    lines = re.sub(r"\r?\n[ \t]", "", block).splitlines()
    out = []
    for ln in lines:
        m = re.match(r"([A-Za-z\-]+)((?:;[^:;]+=(?:\"[^\"]*\"|[^:;]*))*):(.*)$", ln)
        if not m:
            continue
        params = dict(p.split("=", 1) for p in m.group(2).split(";")[1:] if "=" in p)
        out.append((m.group(1).upper(), {k.upper(): v.strip('"') for k, v in params.items()}, m.group(3)))
    return out


def _tz(name):
    if name and ZoneInfo:
        try:
            return ZoneInfo(name)
        except Exception:
            pass
    return None


def parse_dt(value, params):
    """-> (aware datetime, all_day). Floating times are taken as UTC."""
    value = value.strip()
    if params.get("VALUE") == "DATE" or re.fullmatch(r"\d{8}", value):
        d = dt.datetime.strptime(value[:8], "%Y%m%d")
        return d.replace(tzinfo=UTC), True
    d = dt.datetime.strptime(value.rstrip("Z")[:15], "%Y%m%dT%H%M%S")
    if value.endswith("Z"):
        return d.replace(tzinfo=UTC), False
    return d.replace(tzinfo=_tz(params.get("TZID")) or UTC), False


def _rrule(s):
    return dict(p.split("=", 1) for p in s.split(";") if "=" in p)


def _occurrences(start, rule, until_window):
    """Start times of a recurring event (WEEKLY and DAILY; others: just the first)."""
    freq = rule.get("FREQ")
    interval = int(rule.get("INTERVAL", "1") or 1)
    count = int(rule["COUNT"]) if rule.get("COUNT") else None
    until = None
    if rule.get("UNTIL"):
        until, _ = parse_dt(rule["UNTIL"], {})
        if not rule["UNTIL"].endswith("Z") and len(rule["UNTIL"]) > 8:
            until = until.replace(tzinfo=start.tzinfo)
        if len(rule["UNTIL"]) == 8:
            until = until.replace(tzinfo=start.tzinfo) + dt.timedelta(days=1)
    tz = start.tzinfo
    local = start.replace(tzinfo=None)
    n = 0
    if freq == "WEEKLY":
        days = sorted(_DAYS[d[-2:]] for d in rule.get("BYDAY", "").split(",") if d[-2:] in _DAYS) or [local.weekday()]
        wkst = _DAYS.get(rule.get("WKST", "MO"), 0)
        week0 = local - dt.timedelta(days=(local.weekday() - wkst) % 7)
        days = sorted(days, key=lambda d: (d - wkst) % 7)
        w = 0
        while True:
            base = week0 + dt.timedelta(weeks=w * interval)
            for d in days:
                t = base + dt.timedelta(days=(d - wkst) % 7)
                if t < local:
                    continue
                t = t.replace(tzinfo=tz)
                if (until and t > until) or (count is not None and n >= count) or t > until_window:
                    return
                n += 1
                yield t
            w += 1
    elif freq == "DAILY":
        t = local
        while True:
            a = t.replace(tzinfo=tz)
            if (until and a > until) or (count is not None and n >= count) or a > until_window:
                return
            n += 1
            yield a
            t += dt.timedelta(days=interval)
    else:
        yield start


def clean_about(text):
    """Calendar descriptions are bits of HTML: -> (plain text, [{'text', 'url'}]).
    Google's redirect links (google.com/url?q=...) are unwrapped."""
    import urllib.parse
    links = []

    def link(m):
        url = html.unescape(m.group(1))
        u = urllib.parse.urlparse(url)
        if u.netloc.endswith("google.com") and u.path == "/url":
            url = urllib.parse.parse_qs(u.query).get("q", [url])[0]
        label = html.unescape(re.sub(r"<[^>]+>", "", m.group(2))).strip() or url
        if not url.startswith(("http://", "https://")):
            return label
        if url not in [l["url"] for l in links]:
            links.append({"text": label, "url": url})
        # keep the address in the text so it can be shown as a link right there
        return url if label.rstrip("/") == url.rstrip("/") or label.startswith("http") else "%s (%s)" % (label, url)
    t = re.sub(r"(?is)<a\s[^>]*href=[\"']([^\"']+)[\"'][^>]*>(.*?)</a>", link, text or "")
    t = re.sub(r"(?i)<br\s*/?>|</p>|</div>|</li>", "\n", t)
    t = html.unescape(re.sub(r"<[^>]+>", "", t)).replace("\xa0", " ")
    for url in re.findall(r"https?://[^\s<>\"']+", t):      # bare URLs too
        url = url.rstrip(".,)")
        if url not in [l["url"] for l in links]:
            links.append({"text": url, "url": url})
    t = re.sub(r"[ \t]+", " ", re.sub(r"\n\s*\n+", "\n", t)).strip()
    return t, links


def parse_events(ics, start, end):
    """Events overlapping [start, end) as dicts sorted by start:
    {'start', 'end' (ISO UTC), 'all_day', 'title', 'where', 'about', 'links',
     'repeat' (made from a weekly rule, not a dated entry),
     'tba' (a repeat of a series whose dates normally get their own title,
            like 'Game Night' -> 'Game Night: Sega Rally 2': not announced yet)}."""
    series, overrides, singles = {}, {}, []
    for block in re.findall(r"BEGIN:VEVENT\r?\n(.*?)END:VEVENT", ics, re.S):
        ev = {"exdates": set()}
        for name, params, value in _props(block):
            if name in ("DTSTART", "DTEND", "RECURRENCE-ID"):
                ev[name], ev[name + "_allday"] = parse_dt(value, params)
            elif name == "EXDATE":
                for v in value.split(","):
                    ev["exdates"].add(parse_dt(v, params)[0])
            elif name in ("SUMMARY", "LOCATION", "DESCRIPTION", "UID", "STATUS", "RRULE"):
                ev[name] = _unescape(value) if name != "RRULE" else value
        if "DTSTART" not in ev:
            continue
        ev.setdefault("DTEND", ev["DTSTART"] + (dt.timedelta(days=1) if ev["DTSTART_allday"] else dt.timedelta(hours=1)))
        uid = ev.get("UID", "")
        if "RECURRENCE-ID" in ev:
            overrides.setdefault(uid, {})[ev["RECURRENCE-ID"]] = ev
        elif "RRULE" in ev:
            series[uid] = ev
        else:
            singles.append(ev)

    found = []

    def add(ev, s, e, repeat=False, tba=False):
        if ev.get("STATUS", "").upper() == "CANCELLED" or e <= start or s >= end:
            return
        about, links = clean_about(ev.get("DESCRIPTION", ""))
        found.append({"start": s.astimezone(UTC).isoformat(), "end": e.astimezone(UTC).isoformat(),
                      "all_day": ev["DTSTART_allday"], "title": ev.get("SUMMARY", "").strip(),
                      "where": ev.get("LOCATION", "").strip(), "about": about, "links": links,
                      "repeat": repeat, "tba": tba})

    for ev in singles:
        add(ev, ev["DTSTART"], ev["DTEND"])
    for uid, ev in series.items():
        length = ev["DTEND"] - ev["DTSTART"]
        moved = overrides.get(uid, {})
        renamed = any(o.get("SUMMARY", "").strip() != ev.get("SUMMARY", "").strip() for o in moved.values())
        for t in _occurrences(ev["DTSTART"], _rrule(ev["RRULE"]), end):
            if t in ev["exdates"] or t in moved:
                continue
            add(ev, t, t + length, repeat=True, tba=renamed)
    for uid, insts in overrides.items():
        for ev in insts.values():
            add(ev, ev["DTSTART"], ev["DTEND"])
    found.sort(key=lambda e: e["start"])
    return found


def event_game(title, games, about=""):
    """Which game an event is about: 'Game Night UK: ChuChu Rocket!' -> that game's id.
    Falls back to a game named in the description ('Weekly Quake III Arena game.')."""
    t = title.split(":", 1)[1] if ":" in title else title
    key = norm(t)
    names = [(norm(n), g["id"]) for g in games for n in [g["name"]] + g.get("aka", [])]
    if len(key) >= 3:
        for k, gid in names:
            if k == key:
                return gid
        if len(key) >= 5:
            for k, gid in names:
                if k and (key in k or k in key):
                    return gid
    text = norm(about)
    hits = [(len(k), gid) for k, gid in names if len(k) >= 6 and k in text]
    return max(hits)[1] if hits else None


# --------------------------------------------------------------------------- #
# Player cards
# --------------------------------------------------------------------------- #

# Dreamcast Now's player levels, lowest first.
LEVELS = ["Newbie", "Occasional Gamer", "Enthusiastic Gamer", "Addict",
          "Heroic Player", "Frickin' Jedi!", "Master of the Universe"]


def level_rank(level):
    """'Addict' -> 4 (1..7), 0 if unknown."""
    n = norm(level)
    for i, name in enumerate(LEVELS):
        if norm(name) == n:
            return i + 1
    return 0


def flag_emoji(flag):
    """'us' / 'US' -> the flag emoji; an emoji passes through; anything else -> ''."""
    f = (flag or "").strip()
    if re.fullmatch(r"[A-Za-z]{2}", f):
        return "".join(chr(0x1F1E6 + ord(c) - ord("A")) for c in f.upper())
    return f if f and not f.isascii() else ""


def _clean(fragment):
    return html.unescape(re.sub(r"\s+", " ", re.sub(r"<[^>]+>", "", fragment))).strip()


def page_cards(page, section="offline"):
    """Player cards in a section of dreamcast.online/now ('online' / 'offline'):
    [{'name', 'flag', 'level', 'activity', 'seen_min', 'avatar', 'recent': [{'id', 'name'}]}].
    recent = the last/current game first, then the 'Recent' covers."""
    start = page.find('id="player-list-%s"' % section)
    if start < 0:
        return []
    end = page.find('id="player-list-', start + 10)
    out = []
    for card in page[start:end if end > 0 else len(page)].split('class="player-card group')[1:]:
        def grab(pattern):
            m = re.search(pattern, card, re.S)
            return _clean(m.group(1)) if m else ""
        recent = []
        for gid, name in re.findall(r'/covers/[A-Z]{2}/([A-Za-z0-9_\-]+)\.jpg"(?:\s+alt="([^"]*)")?', card):
            if gid not in [r["id"] for r in recent]:
                recent.append({"id": gid, "name": html.unescape(name)})
        seen = grab(r"(Last seen[^<]*)")
        av = re.search(r'<img src="([^"]*gravatar[^"]*)"', card)
        out.append({"name": grab(r"<h3[^>]*>(.*?)</h3>"),
                    "flag": flag_emoji(grab(r"</h3>\s*<span[^>]*>(.*?)</span>")),
                    "level": grab(r'player-card__level[^>]*>(.*?)</p>'),
                    "activity": grab(r'<span class="font-medium text-white">(.*?)</span>') or seen,
                    "seen_min": minutes_ago(seen) if seen else None,
                    "avatar": av.group(1) if av else "", "recent": recent})
    return out


def player_activity(history, today=None, n_days=30):
    """{lower-case name: {'days': [iso dates seen, oldest first], 'games': {game_id: days}}}
    over the last n_days of our own history (Dreamcast Now only shows a week)."""
    today = today or dt.date.today()
    cut = (today - dt.timedelta(days=n_days - 1)).isoformat()
    out = {}
    for day, games in sorted((history or {}).get("days", {}).items()):
        if day < cut:
            continue
        for gid, players in games.items():
            for p in players:
                a = out.setdefault(p.lower(), {"days": [], "games": {}})
                if not a["days"] or a["days"][-1] != day:
                    a["days"].append(day)
                a["games"][gid] = a["games"].get(gid, 0) + 1
    return out


# --------------------------------------------------------------------------- #
# Your own play time
# --------------------------------------------------------------------------- #

MIN_SESSION = 60        # shorter calls (tests, failed logins) don't count as play
COUNT_SESSION = 600     # play time counts from MIN_SESSION, a "session" only from 10 min (VMU swaps, quick log-ins)


def _local_day(ts):
    return dt.datetime.fromtimestamp(ts).date()


def playtime_summary(sessions, now=None, heat_days=370, recent=600):
    """Totals for the 'My play' page from our own session log.
    sessions = [{'start', 'end' (epoch s), 'game', 'gid', 'speed', 'how'}].
    A session that spans midnight counts on the day it started. 'recent' = the newest sessions
    (newest first) for the journal and calendar; 'days' = seconds per day for the calendar."""
    now = now or dt.datetime.now().timestamp()
    today = _local_day(now)
    ss = sorted((s for s in sessions or [] if s.get("end", 0) - s.get("start", 0) >= MIN_SESSION),
                key=lambda s: s["start"])
    dur = lambda s: int(s["end"] - s["start"])
    counts = lambda s: dur(s) >= COUNT_SESSION
    out = {"total": 0, "week": 0, "month": 0, "count": max(sum(map(counts, ss)), 1 if ss else 0), "longest": None,
           "consecutive": 0, "top_speed": 0, "games": [], "days": {}, "recent": []}
    games = {}
    for s in ss:
        d, day = dur(s), _local_day(s["start"])
        age = (today - day).days
        out["total"] += d
        out["week"] += d if age < 7 else 0
        out["month"] += d if age < 30 else 0
        if age < heat_days:
            out["days"][day.isoformat()] = out["days"].get(day.isoformat(), 0) + d
        if not out["longest"] or d > out["longest"]["secs"]:
            out["longest"] = {"secs": d, "game": s.get("game", ""), "day": day.isoformat()}
        key = s.get("gid") or norm(s.get("game")) or "?"
        g = games.setdefault(key, {"game": "", "gid": "", "secs": 0, "sessions": 0, "last": 0})
        g["game"] = s.get("game") or g["game"]
        g["gid"] = s.get("gid") or g["gid"]
        g["secs"] += d
        g["sessions"] += counts(s)
        g["last"] = max(g["last"], s["end"])
        sp = re.match(r"\s*(\d+)", str(s.get("speed") or ""))
        out["top_speed"] = max(out["top_speed"], int(sp.group(1)) if sp else 0)
    for g in games.values():
        g["sessions"] = max(g["sessions"], 1)   # played, if only briefly
    out["games"] = sorted(games.values(), key=lambda g: (-g["secs"], -g["last"]))
    played = {_local_day(s["start"]) for s in ss}
    day = today if today in played else today - dt.timedelta(days=1)   # not played yet today: count up to yesterday
    while day in played:
        out["consecutive"] += 1
        day -= dt.timedelta(days=1)
    out["recent"] = [dict(s, secs=dur(s), counts=counts(s)) for s in reversed(ss[-recent:])]
    return out
