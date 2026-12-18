# GUI backend in C (dreamdial-gui)

Decided 2026-12-15: the Windows version's app backend is C, not the Python GUI
ported. `dreamdial-gui` (in `dreamdial-core/`) replaces `dreamdial/dreamdial_gui.py`
step by step. Both serve the same page (`dreamdial/web/index.html`) and share the
settings file, so they can run side by side on Linux until the C one has
everything. Windows comes first, before any public release.

## How it fits together

- `src/gui_main.c`: the program. Finds the folders (Linux XDG, Windows
  `%LOCALAPPDATA%\DreamDial`), makes the token, opens the window
  (`native/dreamdial-web`, else `native/dreamdial-legacy`, else the browser), and
  quits when the window closes or no page has been connected for 20 s. It stops
  the engine first, which hangs up.
- `src/gui_http.c`: the web server on 127.0.0.1 (token + Host check, HTTP/1.0,
  `/events` stream) and the one event loop. Helper threads only post messages.
- `src/gui_ctl.c`: port of `Controller`: settings (same keys/types/defaults),
  the engine's `@@` lines -> state/info/log events, start/stop, About.
- `src/json.c`: our JSON reader/writer (buf.h, depth/size caps, fuzzed).
- `plat_*`: loopback listen, mutex, child programs (POSIX fork/exec, Win32
  CreateProcess with a handle list), exe folder, open folder/URL.

Run it: `make -C dreamdial-core && dreamdial-core/build/dreamdial-gui`.
Tests: `make test` (`tests/test_gui.py` against `tests/fake_engine.c`, plain + ASan),
`make wintest` (the same under Wine, 64 + 32 bit), `make fuzz` (`fuzz_json`).

## Steps

1. Done: page moved to `dreamdial/web/index.html`.
2. Done 2026-12-15: server, token, `/events`, settings, start/stop, engine `@@`
   lines, About (modem asked with ATI3/AT+GMM), open folders, relaunch, windows,
   quit. Still Python-only (answer "not in the C version yet"): everything below.
3. Done 2026-12-16: phone adapter setup (`/api/ata/*`: find, save, steps, report,
   uptime, setup, undo) in `src/ata.c` (port of `dreamdial_ata.py`). Slow requests
   run on a helper thread and answer through the mailbox (`MAIL_JOB_DONE`); one
   setup/undo at a time, never while the engine runs. Tests: `test_ata` (parsers,
   login hash, against values from the Python module), `test_gui.py` against
   `tests/fake_spa.py` (a pretend SPA112: SIP OPTIONS, login, config/status,
   resync; also compares the report with the Python version's), `fuzz_ata`.
   Checked read-only on the real SPA112: find + report identical to Python.
4. Done 2026-12-17: VMU tab (`/api/vmu`, `/api/vmu/*`, `/vmu/icon`, `/vmu/file`,
   `/vmu/image`, `/vmu-art`): VmuStore ported into `src/vmu.c` (overview, new/edit/
   remove VMU, move/copy with the name-clash, size and one-mini-game checks,
   import of .VMS/.VMI/.DCI and whole-VMU files .bin/.vmu/.dcm, downloads, whole-VMU
   export). Save text goes Shift-JIS -> UTF-8 through `src/sjis_table.h`, made from
   Python's own codec (`tools/make_sjis_table.py`); the Dreamcast page's text now
   follows that codec too (unmapped codes -> `?`, as Python). Tests: `test_gui.py`
   runs every request against the C program and a Python VmuStore side by side and
   compares replies, overviews, downloads, icons and whole-VMU files; `fuzz_vmu_import`.
   Checked on a copy of the real save folder: overview identical to Python.
5. Web feeds over mbedTLS.
   - 5a done 2026-12-17: the read-only feeds `/api/sylverant`, `/api/games`
     (+ popularity, history in popularity.json), `/api/events` (`?from=&to=`) and
     `/api/players`, in `src/feeds.c` (the dreamdial_games.py parsers: HTML text
     with Python's `html.unescape` rules through `src/html_entities.h`, made by
     `tools/make_html_entities.py`; the iCalendar reader with RRULE/EXDATE/
     overrides; time zones from the feed's own VTIMEZONE blocks, so Windows needs
     no tz database). Fetches run on job threads, one at a time behind a lock,
     cached like Python (50 s / 1 h, 60 s before retrying a site that failed,
     the last good copy kept); HTTPS roots load on the first fetch.
     Tests: `tests/feeds_crosscheck.py` runs every parser in C and Python on the
     same input (made-up cases + copies of the real feeds in build/feeds-live,
     which stay out of git) and compares the JSON; `test_gui.py` runs the four
     routes against a fake feeds server (`DREAMDIAL_TEST_FEEDS`, tests only);
     `fuzz_feeds`. Checked live: all four answer from the real sites.
   - 5b done 2026-12-17: Dreamcast Now from the app. `/api/dcnow/profile`,
     `/api/profile`, `/api/gravatar`, `/api/dcnow/id` in `src/dcnow_site.c`
     (the configure form over plain http, its CSRF cookie and the jQuery-style
     headers: the HTTPS client got extra request headers and Set-Cookie
     capture; MD5 for the email hash in `src/md5.c`, as our mbedTLS leaves MD5
     out; `plat_resolve_ipv4` so dreampi.local resolves through the OS's mDNS).
     These run as jobs; `/api/dcnow/id` changes the settings when its reply is
     back on the loop. The play log (`src/playlog.c`, the same playtime.json)
     and `/api/playtime` (`feeds_playtime_summary`). Every 30 s while
     connected a helper thread asks users.json what we play (the game, its
     cover, learning the server's name into learned_games.json); the name is
     pushed 45 s after connecting. Tests: feeds_crosscheck (the summary in four
     time zones, MD5, URL encoding, MAC -> ID; 1030 comparisons, 0 mismatched),
     test_gui test_dcnow against a fake site (CSRF cookie, a taken name, the
     form's errors, a fake DreamPi; with DREAMDIAL_TEST_FEEDS the watch and push
     run after 1 s), fuzz_http for the cookie reader. Checked live: profile
     read and the summary of the real playtime.json match Python.
6. Discord Rich Presence (Unix socket; Windows named pipe).
7. Handshake speaker (`src/speaker.c`; 2026-12-18). The GUI makes a FIFO
   (`$XDG_RUNTIME_DIR/dreamdial-gui-<uid>-handshake.fifo`; Windows: the named
   pipe `\\.\pipe\dreamdial-handshake-<pid>`) and plays it through paplay,
   pw-cat or aplay (Windows: waveOut), with small buffers that drop instead of
   queueing. The engine got the Windows side of `--listen` (a PIPE_NOWAIT
   client that keeps samples aligned when a full pipe takes an odd byte count).
   Fixes the old "keep listening only applies at Start" bug: the engine always
   gets `--listen-always`, and the speaker decides live what is heard: nothing
   with the sound off, and from the engine's CONNECT (its first speed line, or
   "connected") only 0.5 s more unless "keep listening" is on, fading 30 ms.
   Both settings work mid-call. Muted = no player stream left open. Tests:
   test_gui test_speaker with the fake engine's "speaker" mode and
   DREAMDIAL_SPEAKER_FILE (handshake + 0.5 s, the whole call, nothing), Linux
   and Wine.
8. Windows window host (WebView2), then switch Linux over and move the Python
   GUI into an archive folder (kept for reference, not shipped, not deleted).

## Differences from dreamdial_gui.py (on purpose)

- The Apple USB Modem softmodem isn't in dreamdial-core yet: Start shows an
  error instead of starting the Python engine as root.
- No password prompt path (pkexec/sudo): the C engine needs no root.
- Handshake speaker: cut by the GUI (live settings), not by the engine at
  Start; the FIFO has its own name (`dreamdial-gui-...`), so it never clashes
  with a running Python GUI.
- `ata_ports` takes a number (Python's type check only accepted `null`, so the
  number of ports was never saved there).
- The adapter's address must be typed as numbers (192.168.1.50); Python also took
  a host name.
- VMU tab: a VMU name that isn't text (a number) is ignored when renaming
  (Python turned it into text); a failed write says "couldn't write the save"
  instead of Python's OS error text.
- Feeds: an RRULE with INTERVAL=0 (or less) counts as 1 (Python would loop
  forever on it).
- Dreamcast Now: emails and names are lowercased ASCII-only for the MD5 and
  for finding you in users.json (Python lowercases all of Unicode). Site
  errors read "HTTP Error 404" (no reason phrase), and a DreamPi that answers
  JSON that isn't an object gets "answered, but not like a DreamPi does"
  (Python crashed). A users.json answer that comes back after the call ended
  is ignored.
- Play log: sessions Python couldn't read either (not objects, times that
  aren't numbers) are skipped instead of failing the whole page.
- status.xml: Python's pattern skipped the first item after the opening tag (the
  firmware version on the SPA112); fixed in both.

## To do: logs per call (user idea 2026-12-15)

Today every run appends to one `dreamdial-core.log` (the previous run kept as
`.1`). Wanted: separate logs by date and call, e.g.
`logs/2026-12-15/2104-call.log` (one per call, plus the session's start-up/
listening lines), so a call can be found and sent without digging. Fits with
"Your last calls" history (docs/ata-gui-mockups.html step 5). Decide: per call
vs per session, how long to keep them, and what the LCD's log-file link opens.
