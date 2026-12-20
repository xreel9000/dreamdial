# DreamDial: the archived Python app

> **Archived on 2026-12-20.** The first DreamDial beta runs only on the C engine
> (`dreamdial-core` + `dreamdial-gui`). This Python version is kept so it can still
> be run for side-by-side tests, but it gets no new features.
>
> Run it from this folder: `python3 dreamdial_gui.py` (GUI) or `sudo python3 dreamdial_engine.py`.
> It still uses the shared files in `../../dreamdial/` (web page, `games.json`, logos,
> `native/` windows, `dcnat.txt`, `softv90-test-args.txt`) and the SoftV90 Python tools in
> `../../src/hw/`. Its tests are `tests/test_dreamdial_*.py` (pytest, from the repository root),
> and `dreamdial-core`'s crosschecks still compare against it.
>
> Everything below is the README as it was when the Python app was the main one.


**DreamPi for your PC.** Dreamcast dial-up without the Raspberry Pi or VM: run it on a
normal PC (it also works from a USB key). Your PC keeps working normally while it runs.
Linux today; Windows (the C engine in `../dreamdial-core`) is on the way.

DreamDial was called "DreamPi for Linux" before. Its folders moved from
`~/.config/dreampi-linux` and `~/.local/share/dreampi-linux` to `.../dreamdial`; the GUI
moves your settings, VMU saves and play history over the first time it starts.

Based on [DreamPi](https://github.com/Kazade/dreampi) (MIT, © Luke Benstead) and
the packet-fix helpers by Jonas Karlsson (MIT), re-implemented in Python.

## What you need

- A USB voice modem (the same ones DreamPi supports, e.g. Conexant-based)
- A line voltage inducer between the modem and the Dreamcast
- On the PC: `python3` (3.7+), `pppd`, and `iptables` (or `nft` for the basics)
  - Arch/CachyOS: `sudo pacman -S ppp`
  - Debian/Ubuntu: `sudo apt install ppp`

No Python packages are needed.

The dial tone is generated, by default the North American one (350 + 440 Hz at
−13 dBm0 per tone, ITU-T E.300 Suppl. 3). Other regions: `--dial-tone uk` (350 + 450 Hz),
`europe` (425 Hz), `france` (440 Hz), `japan` (400 Hz), or Settings > Modem > Dial tone;
one-tone regions play 3 dB louder so the total power is the same. The softmodem and
dreamdial-core use the same list. `dial-tone-samples/` holds comparison recordings
(DreamPi's recording vs the generated tone).

## Run

**With the GUI** (run as your normal user, not sudo):

```sh
python3 dreamdial_gui.py
```

It opens in its own window (app mode if Chromium, Chrome, Brave, Edge or
Vivaldi is installed, otherwise a normal browser tab). Press **Start**.

With a hardware (voice) modem, Start runs the C engine (`../dreamdial-core`, build it once
with `make -C dreamdial-core`) as you, with no password. Your user needs access to the
modem port: if it says "No permission to use the modem", the log names the group to join
(`uucp` on Arch, `dialout` on Debian/Ubuntu), or install `60-dreampi-modems.rules` (it also
tells ModemManager to leave the modem alone, which the C engine can't do without root).
With the Apple USB Modem (softmodem), Start still asks for your password and runs the
Python engine as root; if your desktop's password dialog doesn't work, the window asks
for it itself and uses sudo. You get:

- the live connection status, a timer, the game server the Dreamcast last looked up, and the log
- a **Dreamcast Now** profile: set your username and Gravatar avatar directly.
  It's the same form as dreamcast.online/now/configure, but it skips the
  "detect your DreamPi on the network" step that often fails.
- who's online right now, with game covers
- settings toggles, saved in `~/.config/dreamdial/settings.json`

The UI only listens on 127.0.0.1 and needs a secret token in its URL. Closing the
window stops DreamPi and quits.

**From a terminal:**

```sh
sudo python3 dreamdial_engine.py
```

Use `python3 script.py` instead of `./script.py`, because USB keys are often
mounted `noexec`. When it says `Waiting for the Dreamcast to dial...`, connect
from the Dreamcast as usual. Any phone number works. Press **Ctrl+C** to stop.

| Option | Use |
|---|---|
| `--port-forwarding` | forward game ports to the Dreamcast (adds UPnP mappings on the router if it supports UPnP) |
| `--pap` | ask the Dreamcast for a PAP login like DreamPi does. Try this if a game fails at login |
| `-v` | verbose (shows modem commands and pppd debug output) |
| `--modem auto\|at\|softv90` | `softv90` = Apple USB Modem + this project's V.90 software modem (see below); `auto` (default) uses it when the Apple modem is plugged in |
| `--device /dev/ttyACM0` | skip auto-detection (voice modems) |
| `--no-dcnow` | don't report to Dreamcast Now |
| `--no-fixes` / `--no-redirects` / `--no-dns-proxy` | turn off individual DreamPi features |
| `--dial-tone REGION` | dial tone of a region: north-america (default), uk, europe, france, japan |
| `--tone-level DBM0` | standard tone level per tone (default −13) |
| `--no-dial-tone` | send silence instead of a dial tone |
| `--dns IP` | different upstream DNS server (repeatable) |
| `--local-ip` / `--dc-ip` | choose the private PPP link addresses |
| `--no-vmu` | don't serve the VMU saves page to the Dreamcast |
| `--vmu-dir DIR` | where VMU saves are kept (default `~/.local/share/dreamdial/vmu`) |

## SoftV90: the Apple USB Modem as a real V.90 modem

With the Apple USB Modem (05ac:1401) the PC itself is the modem: `../src/hw/pppbridge.py`
(this repository's SoftV90: V.90 downstream up to 48k on the Dreamcast, V.34 upstream up to
31.2k, V.42 error correction + V.42bis compression) answers the Dreamcast and hands PPP to pppd.
Everything else above (NAT, DNS proxy, Dreamcast Now, game fixes, VMU page) works the same.
In the GUI pick it under Settings → Modem (Auto picks it when the Apple modem is plugged in).
It needs the built libraries (`make` in the repository root) and numpy. Each call writes its
log to `captures/<date>/` in the repository.

## Phone adapter (ATA)

A SIP phone adapter (ATA) can replace the inducer: it powers the line and plays the dial tone,
and the softmodem talks to it over the home network (SIP + RTP, G.711 µ-law; `../src/hw/sipline.py`).
Any SIP adapter works for calls. Settings › **Phone adapter** finds it on the network (SIP OPTIONS),
sets up known models automatically (Cisco SPA112/SPA122 so far, `dreamdial_ata.py`) and shows
written steps for the rest. Before changing anything it saves the adapter's settings to
`~/.config/dreamdial/ata/` (Undo puts them back). It refuses adapters that are signed in to a phone
company or managed remotely by one. Calls run on the Python softmodem as root for now (the C
engine has no softmodem yet). This PC's firewall must let in UDP 5060 and 40000-40001.

## DreamPi features included

| DreamPi | Here |
|---|---|
| Dial tone, DTMF detection, answer, pppd | same modem commands |
| dnsmasq → revival DNS servers | built-in DNS proxy (it also prints what the Dreamcast looks up) |
| Dreamcast Now status | same API. It sends a hash of this PC's MAC address and a hash of the game hostname |
| `dcnatrules` (redirects dead server IPs) | same list, downloaded at start and cached in `dcnat.txt` |
| `dcgamespy` (SYN+PSH fix) / `dc2k2` (NBA 2K2 challenges) / `dcvoip` (Planet Ring voice) | re-implemented in Python via NFQUEUE. A self-test at startup turns them off if the kernel won't accept modified packets |
| TTL 30→64 fix, PowerSmash double-SYN fix | same iptables rules |
| `--enable-port-forwarding` (UPnP) | `--port-forwarding`, same port list, and mappings are removed again on exit |

## VMU saves

While the Dreamcast is connected, open **`http://vmu.local`** in its web browser
(Planetweb or Dream Passport). From there you can back up a save from the VMU to the PC,
or pick a stored save and **Save** it back to a VMU. The page is served on the
PC's end of the PPP link, and only the Dreamcast can reach it.

The GUI's **VMU** tab manages the same folder: drop in `.VMS`/`.VMI` or `.DCI` files
(DreamShell, emulators), download saves as `.DCI` or `.VMS`+`.VMI`, or delete them.
Saves are stored as `NAME.VMS` + `NAME.VMI`, the same layout as
[dreamcast-cloud-vmu](https://github.com/RobertDaleSmith/dreamcast-cloud-vmu)'s `uploads/`
folder, so you can copy saves between the two. The browser upload decoding follows
dreamcast-cloud-vmu (MIT, © Robert Dale Smith) and
[dreamuploader](https://github.com/ticky/dreamuploader) (MIT, by ticky),
and the Dreamcast page's layout follows dreamcast-cloud-vmu's.

Copy-protected saves (e.g. Phantasy Star Online characters) may be refused by the
browser or by the game on another VMU. That's how the Dreamcast works, not a bug here.

## Not included

- **Netlink / XBAND direct dial** (calling another player's Dreamcast, e.g. by
  dialling `0`, `#ip#` or the XBAND numbers). It's 2,000+ lines, needs a
  Pi-only binary for DCNet mode and optional extra USB hardware.
- **DCNet VPN**. The VPN configs ship inside the DreamPi SD image, not in the source code.
  The one server redirect that needs the VPN is skipped.
- Auto-updater, web config page, BBA mode (for the Broadband Adapter, not the modem).

## What it changes on the PC (all undone on exit)

- Python engine only: stops ModemManager if it is running (it fights over USB modems), and restarts
  it on exit. The C engine runs without root and relies on `60-dreampi-modems.rules` instead
- Turns on IPv4 forwarding if it was off, and restores the old value on exit
- Adds iptables rules that match only the Dreamcast's private IP (NAT, DNS,
  redirects, packet fixes, and with `--port-forwarding` the game ports arriving
  on your LAN interface), and removes them on exit
- With firewalld: runtime-only masquerade/trusted-source rules
- With `--port-forwarding` and a UPnP router: port mappings, deleted on exit
- With `--pap` only: temporarily rewrites `/etc/ppp/pap-secrets`, and restores it on exit

The Dreamcast gets its own private link (e.g. `10.250.250.2`) and is NATed
through the PC. DreamPi instead gives it an IP on your home network.
