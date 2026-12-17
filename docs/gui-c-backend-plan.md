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
   - 5b: Dreamcast Now profile/ID/gravatar, play log + playtime, the Dreamcast
     Now watch (game learning), profile push after connect.
6. Discord Rich Presence (Unix socket; Windows named pipe).
7. Handshake speaker (Linux FIFO + paplay; Windows waveOut).
8. Windows window host (WebView2), then switch Linux over and delete the Python GUI.

## Differences from dreamdial_gui.py (on purpose)

- The Apple USB Modem softmodem isn't in dreamdial-core yet: Start shows an
  error instead of starting the Python engine as root.
- No password prompt path (pkexec/sudo): the C engine needs no root.
- `ata_ports` takes a number (Python's type check only accepted `null`, so the
  number of ports was never saved there).
- The adapter's address must be typed as numbers (192.168.1.50); Python also took
  a host name.
- VMU tab: a VMU name that isn't text (a number) is ignored when renaming
  (Python turned it into text); a failed write says "couldn't write the save"
  instead of Python's OS error text.
- Feeds: an RRULE with INTERVAL=0 (or less) counts as 1 (Python would loop
  forever on it).
- status.xml: Python's pattern skipped the first item after the opening tag (the
  firmware version on the SPA112); fixed in both.

## To do: logs per call (user idea 2026-12-15)

Today every run appends to one `dreamdial-core.log` (the previous run kept as
`.1`). Wanted: separate logs by date and call, e.g.
`logs/2026-12-15/2104-call.log` (one per call, plus the session's start-up/
listening lines), so a call can be found and sent without digging. Fits with
"Your last calls" history (docs/ata-gui-mockups.html step 5). Decide: per call
vs per session, how long to keep them, and what the LCD's log-file link opens.
