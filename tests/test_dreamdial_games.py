# SPDX-License-Identifier: MPL-2.0
"""DreamDial games list, Dreamcast Now popularity and the events calendar parser."""
import datetime as dt
import importlib.util
import json
import os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_spec = importlib.util.spec_from_file_location("dreamdial_games", os.path.join(ROOT, "archive", "python-app", "dreamdial_games.py"))
G = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(G)
UTC = dt.timezone.utc


def test_shipped_list_loads_and_is_sane():
    data = G.load_games(os.path.join(ROOT, "dreamdial", "games.json"))
    games = data["games"]
    assert len(games) > 80
    ids = [g["id"] for g in games]
    assert len(ids) == len(set(ids))
    assert all(g["status"] in ("online", "offline", "wip") for g in games)
    pso = next(g for g in games if g["id"] == "PSO")
    assert pso["dcnow"] == ["PSO"]
    assert next(g for g in games if g["id"] == "Q3")["dcnow"] == ["Q3", "Q3C"]
    assert next(g for g in games if g["id"] == "aero-dancing-f")["dcnow"] == []


def test_user_copy_wins(tmp_path):
    mine = tmp_path / "games.json"
    mine.write_text(json.dumps({"updated": "x", "games": [{"id": "A", "name": "A game"}]}))
    assert G.load_games(str(mine), os.path.join(ROOT, "dreamdial", "games.json"))["games"][0]["name"] == "A game"
    bad = tmp_path / "bad.json"
    bad.write_text("{nope")
    assert len(G.load_games(str(bad), os.path.join(ROOT, "dreamdial", "games.json"))["games"]) > 80


def test_minutes_ago():
    assert G.minutes_ago("Last seen 3\xa0days, 4\xa0hours ago") == 3 * 1440 + 240
    assert G.minutes_ago("Last seen 1\xa0minute ago") == 1
    assert G.minutes_ago("0\xa0minutes") == 0
    assert G.minutes_ago("Last seen an hour ago") == 60
    assert G.minutes_ago("whenever") is None


PAGE = """
<div id="player-list-online"></div>
<div id="player-list-offline">
 <div class="player-card group x"><h3 class="t">Ann</h3><p> Last seen 2&nbsp;hours ago </p>
   <img src="/static/img/games/covers/US/PSO.jpg" alt="Phantasy Star Online" />
   <img src="/static/img/games/covers/US/PSO.jpg" alt="Phantasy Star Online" />
   <img src="/static/img/games/covers/US/Q3C.jpg" alt="Quake 3 Custom Maps" /></div>
 <div class="player-card group x"><h3 class="t">Bob</h3><p> Last seen 3\xa0days, 1\xa0hour ago </p>
   <img src="/static/img/games/covers/US/NEWGAME.jpg" alt="New Game" /></div>
 <div class="player-card group x"><h3 class="t">Old</h3><p> Last seen 9\xa0days ago </p>
   <img src="/static/img/games/covers/US/PSO.jpg" alt="Phantasy Star Online" /></div>
</div>"""


def test_page_players_and_popularity():
    pl = G.page_players(PAGE.replace("&nbsp;", "\xa0"))
    assert [p["name"] for p in pl] == ["Ann", "Bob", "Old"]
    assert pl[0]["games"] == ["PSO", "Q3C"] and pl[0]["seen_min"] == 120
    online = [{"username": "Cal", "current_game": "Q3", "current_game_display": "Quake 3 Arena",
               "recent_games": [{"id": "Q3", "description": "Quake 3 Arena"}, {"id": "PSO", "description": "Phantasy Star Online"}]}]
    pop = G.popularity(online, pl)
    assert pop["Q3"] == {"now": 1, "day": 1, "week": 1, "month": 1, "name": "Quake 3 Arena"}
    assert pop["PSO"]["now"] == 0 and pop["PSO"]["day"] == 2 and pop["PSO"]["week"] == 2   # "Old" is past a week
    assert pop["NEWGAME"]["day"] == 0 and pop["NEWGAME"]["week"] == 1

    games = [{"id": "Q3", "name": "Quake III Arena", "status": "online", "dcnow": ["Q3", "Q3C"], "aka": []},
             {"id": "PSO", "name": "Phantasy Star Online", "status": "online", "dcnow": ["PSO"], "aka": []},
             {"id": "x", "name": "Gone Game", "status": "offline", "dcnow": [], "aka": []}]
    rows = {r["id"]: r for r in G.games_with_popularity(games, pop, G.dcnow_names(PAGE))}
    assert rows["Q3"]["now"] == 1 and rows["Q3"]["week"] == 2          # Q3 + Q3C (Ann)
    assert rows["x"]["week"] == 0 and rows["x"]["cover"] == ""
    assert rows["NEWGAME"]["name"] == "New Game" and rows["NEWGAME"]["status"] == "online"


ICS = """BEGIN:VCALENDAR
BEGIN:VEVENT
DTSTART;TZID=America/New_York:20261104T210000
DTEND;TZID=America/New_York:20261104T223000
RRULE:FREQ=WEEKLY;BYDAY=WE
EXDATE;TZID=America/New_York:20261118T210000
UID:night@x
SUMMARY:Game Night
END:VEVENT
BEGIN:VEVENT
DTSTART;TZID=America/New_York:20261111T213000
DTEND;TZID=America/New_York:20261111T230000
RECURRENCE-ID;TZID=America/New_York:20261111T210000
UID:night@x
SUMMARY:Game Night: Dee Dee Planet
END:VEVENT
BEGIN:VEVENT
DTSTART;TZID=America/New_York:20261125T210000
DTEND;TZID=America/New_York:20261125T223000
RECURRENCE-ID;TZID=America/New_York:20261125T210000
UID:night@x
STATUS:CANCELLED
SUMMARY:Game Night
END:VEVENT
BEGIN:VEVENT
DTSTART;TZID=Europe/London:20261101T200000
DTEND;TZID=Europe/London:20261101T220000
RRULE:FREQ=WEEKLY;INTERVAL=3;BYDAY=SU;UNTIL=20261201T000000Z
UID:uk@x
SUMMARY:Fraggin' Sunday
DESCRIPTION:Weekly Quake III Arena game\\, bring friends.
END:VEVENT
BEGIN:VEVENT
DTSTART:20261106T170000Z
DTEND:20261106T180000Z
UID:one@x
SUMMARY:One-off
 with a folded line
END:VEVENT
BEGIN:VEVENT
DTSTART;VALUE=DATE:20261107
DTEND;VALUE=DATE:20261108
UID:allday@x
SUMMARY:Anniversary
END:VEVENT
END:VCALENDAR
""".replace("\n", "\r\n")


def test_parse_events_recurrence_overrides_and_timezones():
    evs = G.parse_events(ICS, dt.datetime(2026, 11, 1, tzinfo=UTC), dt.datetime(2026, 12, 3, tzinfo=UTC))
    got = [(e["start"][:16], e["title"]) for e in evs]
    assert got == [
        ("2026-11-01T20:00", "Fraggin' Sunday"),                 # London, GMT
        ("2026-11-05T02:00", "Game Night"),                      # 21:00 EST
        ("2026-11-06T17:00", "One-offwith a folded line"),
        ("2026-11-07T00:00", "Anniversary"),
        ("2026-11-12T02:30", "Game Night: Dee Dee Planet"),      # moved by 30 min
        ("2026-11-22T20:00", "Fraggin' Sunday"),                 # every 3 weeks
    ]                                    # 18th excluded, 25th cancelled, Dec 3 02:00 UTC past the window
    assert next(e for e in evs if e["title"] == "Anniversary")["all_day"]
    assert next(e for e in evs if e["title"] == "Fraggin' Sunday")["about"] == "Weekly Quake III Arena game, bring friends."


def test_parse_events_window_start_cuts_old_ones():
    evs = G.parse_events(ICS, dt.datetime(2026, 11, 20, tzinfo=UTC), dt.datetime(2026, 12, 10, tzinfo=UTC))
    assert [e["start"][:10] for e in evs] == ["2026-11-22", "2026-12-03"]   # Fraggin' Sunday ended Dec 1


def test_event_game():
    games = [{"id": "CHUCHU", "name": "ChuChu Rocket!", "aka": []},
             {"id": "Q3", "name": "Quake III Arena", "aka": ["Quake 3 Arena"]},
             {"id": "MONACO", "name": "Monaco Grand Prix Online", "aka": ["Monaco Online"]}]
    assert G.event_game("Game Night UK: ChuChu Rocket!", games) == "CHUCHU"
    assert G.event_game("Game Night: Monaco Online", games) == "MONACO"
    assert G.event_game("Fraggin' Friday", games, "Weekly Quake III Arena game.") == "Q3"
    assert G.event_game("Saturday Night Sportsball", games, "All the sports games.") is None
    assert G.event_game("Game Night", games) is None


def test_history_gives_a_month():
    pl = G.page_players(PAGE.replace("&nbsp;", "\xa0"))
    online = [{"username": "Cal", "current_game": "Q3"}]
    now = dt.datetime(2026, 12, 2, 13, 0)
    h = G.record_history({}, online, pl, now)
    assert h["days"]["2026-12-02"] == {"Q3": ["Cal"], "PSO": ["Ann"]}     # Ann: last game, 2 h ago
    assert h["days"]["2026-11-29"] == {"NEWGAME": ["Bob"]}
    assert h["days"]["2026-11-23"] == {"PSO": ["Old"]}
    h = G.record_history(h, online, pl, now)                               # recording twice adds nothing
    assert h["days"]["2026-12-02"]["Q3"] == ["Cal"]
    h["days"]["2026-10-01"] = {"PSO": ["Ancient"]}
    h = G.record_history(h, [], [], now)
    assert "2026-10-01" not in h["days"] and h["since"] == "2026-11-23"   # older than 35 days dropped
    pop = G.popularity(online, pl, h, now.date())
    assert pop["PSO"]["week"] == 1 and pop["PSO"]["month"] == 2            # "Old" (9 days ago) counts for the month


def test_tba_marks_unannounced_repeats_only():
    evs = G.parse_events(ICS, dt.datetime(2026, 11, 1, tzinfo=UTC), dt.datetime(2026, 12, 10, tzinfo=UTC))
    night = {e["start"][:10]: e for e in evs if e["title"].startswith("Game Night")}
    assert not night["2026-11-12"]["tba"] and not night["2026-11-12"]["repeat"]   # renamed date: announced
    assert night["2026-12-03"]["tba"] and night["2026-12-03"]["repeat"]           # plain repeat of a renamed series
    frag = [e for e in evs if e["title"] == "Fraggin' Sunday"]
    assert frag and all(e["repeat"] and not e["tba"] for e in frag)              # series never renamed: not TBA


def test_clean_about_links():
    text, links = G.clean_about('More info here:<br><br><a href="https://www.google.com/url?q=https://dc-talk.com/t?t%3D1&amp;sa=D" '
                                'target="_blank">https://dc-talk.com/t?t=1</a>')
    assert text == "More info here:\nhttps://dc-talk.com/t?t=1"
    assert links == [{"text": "https://dc-talk.com/t?t=1", "url": "https://dc-talk.com/t?t=1"}]
    text, links = G.clean_about('Get maps from\xa0<a href="https://x.net/dl/">the downloads page</a>. Or https://y.org/a.')
    assert text == "Get maps from the downloads page (https://x.net/dl/). Or https://y.org/a."
    assert [l["url"] for l in links] == ["https://x.net/dl/", "https://y.org/a"]
    assert G.clean_about('<a href="javascript:alert(1)">hi</a>') == ("hi", [])


CARD = '''<div id="player-list-offline"><div class="player-card group x">
<img src="//www.gravatar.com/avatar/abc/" alt="" class="h-14" />
<h3 class="truncate">Sqigley</h3>
                <span class="shrink-0">🇺🇸</span>
<p class="player-card__level truncate">
    Frickin&#x27; Jedi!
</p>
<p>Last seen 2 hours, 5 minutes ago</p>
<img src="/static/img/games/covers/US/SRALLY2.jpg" alt="Sega Rally 2" title="Sega Rally 2" />
<img src="/static/img/games/covers/US/SRALLY2.jpg" alt="Sega Rally 2" title="Sega Rally 2" />
<img src="/static/img/games/covers/US/AFO.jpg" alt="Alien Front Online" title="Alien Front Online" />
</div></div>'''


def test_page_cards():
    [c] = G.page_cards(CARD)
    assert c["name"] == "Sqigley" and c["flag"] == "🇺🇸" and c["level"] == "Frickin' Jedi!"
    assert c["seen_min"] == 125 and c["avatar"] == "//www.gravatar.com/avatar/abc/"
    assert c["recent"] == [{"id": "SRALLY2", "name": "Sega Rally 2"}, {"id": "AFO", "name": "Alien Front Online"}]
    assert G.level_rank(c["level"]) == 6 and G.level_rank("Newbie") == 1 and G.level_rank("???") == 0
    assert G.page_players(CARD) == [{"name": "Sqigley", "seen_min": 125, "games": ["SRALLY2", "AFO"]}]
    assert G.page_cards(CARD, "online") == []


def test_flag_emoji():
    assert G.flag_emoji("ca") == "🇨🇦" and G.flag_emoji("🇺🇸") == "🇺🇸"
    assert G.flag_emoji("") == "" and G.flag_emoji("usa") == ""


def test_player_activity():
    hist = {"days": {"2026-11-01": {"PSO": ["Old"]},
                     "2026-11-30": {"PSO": ["Bob"], "AFO": ["bob"]},
                     "2026-12-02": {"PSO": ["Bob", "Amy"]}}}
    a = G.player_activity(hist, dt.date(2026, 12, 2))
    assert a["bob"] == {"days": ["2026-11-30", "2026-12-02"], "games": {"PSO": 2, "AFO": 1}}
    assert a["amy"]["days"] == ["2026-12-02"] and "old" not in a


def test_playtime_summary():
    day = lambda d, h=20: dt.datetime(2026, 12, d, h).timestamp()
    ss = [{"start": day(1), "end": day(1) + 3600, "game": "Sega Rally 2", "gid": "SRALLY2", "how": "ended", "speed": "49333 / 31200 bit/s"},
          {"start": day(2), "end": day(2) + 1800, "game": "Sega Rally 2", "gid": "SRALLY2", "how": "dropped"},
          {"start": day(2, 21), "end": day(2, 21) + 600, "game": "", "gid": "", "how": "ended"},
          {"start": day(2, 22), "end": day(2, 22) + 20, "game": "Quake III Arena"},     # too short
          {"start": dt.datetime(2026, 10, 1).timestamp(), "end": dt.datetime(2026, 10, 1).timestamp() + 7200, "game": "PSO", "gid": "PSO"}]
    s = G.playtime_summary(ss, now=day(3, 12))
    assert s["count"] == 4 and s["total"] == 3600 + 1800 + 600 + 7200
    assert s["week"] == 6000 and s["month"] == 6000
    assert s["top_speed"] == 49333 and G.playtime_summary([], now=day(3))["top_speed"] == 0
    assert s["consecutive"] == 2                # Dec 1 + 2; Dec 3 not played yet
    assert s["longest"] == {"secs": 7200, "game": "PSO", "day": "2026-10-01"}
    assert [g["game"] for g in s["games"]] == ["PSO", "Sega Rally 2", ""]
    assert s["games"][1]["secs"] == 5400 and s["games"][1]["sessions"] == 2
    assert s["days"]["2026-12-02"] == 2400 and s["recent"][0]["secs"] == 600
    assert G.playtime_summary([], now=day(3))["consecutive"] == 0
