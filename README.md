# DreamDial

**The Ultimate PC-DC Setup.** Get your Dreamcast online with the PC you already have.

Connecting a Dreamcast through a PC used to mean dial-up server settings, scripts and luck.
DreamDial does it in one app. Plug the Dreamcast into a modem or a phone adapter, press
**Start**, and dial. DreamDial answers the call and shares your PC's internet connection.

It grew out of [DreamPi](https://github.com/Kazade/dreampi), so the servers, game fixes and
modems you know from it work here too, without the Raspberry Pi. Your PC keeps working
normally while it runs. Old PCs with a dial-up modem can call it as well.

## What's in the app

- **First-time setup**: pick your hardware, see how to wire it, check that it's found, dial.
- **Home**: a little LCD with the call's status, speed and the game being played, a live log,
  and who's on Dreamcast Now.
- **My play**: your play time per game, by month or as a list, with cover art.
- **Games**: the Dreamcast games that work online, and who's playing right now.
- **Events**: the community's game nights on a calendar.
- **News**: the latest from Dreamcast sites.
- **VMU Cloud**: back up your VMU saves to the PC and put them back. Open **`http://vmu`** in
  the Dreamcast's web browser, or manage the same saves in the app.
- **Sylverant**: Phantasy Star Online server status.
- **Dreamcast Now and Discord**: show your friends what you're playing.
- **Game fixes and server redirects**: the ones DreamPi users rely on, built in, plus port
  forwarding for games that need it.
- **Themes**: Console, Classic, System Menu, Midnight and Colors, in orange or PAL blue.
- **Retro**: a second, lighter app with most of the same features, for older PCs.

## What you can connect with

| | Line voltage inducer | Speed | Works on |
|---|---|---|---|
| **USB or serial voice modem**, like DreamPi uses | needed (9 V is usually enough) | up to 33.6k | Linux, Windows |
| **Phone adapter (ATA)** with SIP, like the Cisco SPA112 (experimental) | not needed | usually around 40k | Linux, Windows |
| **Apple USB Modem** (experimental) | needed (about 22-23 V) | usually around 40k | Linux |

DreamDial can set up the Cisco SPA112 and SPA122 for you. Several other adapters have
automatic setup too, but nobody has tried it on a real one yet: Cisco ATA 191 and 192,
Linksys PAP2T, SPA2102 and SPA3102, Grandstream HT801 V2 and HT802 V2. For the rest, the app
shows the steps.

## SoftV90, the built-in softmodem

A softmodem is a modem whose real work is done by its driver on the PC. **SoftV90** replaces
that driver with DreamDial's own code, and it can do something the original can't: answer as
the internet provider's end of a V.90 (56k) call. Two ordinary modems stop around 33.6k.

For now it works with:

- **Phone adapters (ATA)** on Linux and Windows. There's no modem at all: SoftV90 is the modem.
- **The Apple USB Modem** on Linux only.

It's still in progress. Dreamcast calls usually connect around 40k, but some slow down or
retrain along the way. Support for more softmodems is planned.

## DreamDial for all

The goal is to run on whatever PC, or console, you have next to the Dreamcast.

| System | Status |
|---|---|
| Linux | ✅ Supported |
| Windows 10 and 11 | 🧪 Works, needs more testing |
| Windows 7 | 🧪 Not tested yet |
| Windows XP | 🧪 Experimental |
| Windows 98 | 🗓️ Planned |
| MS-DOS | 🗓️ Planned |
| PlayStation 2 | 🗓️ Planned |
| Android | 💭 Maybe |

Also planned:

- More modems, including older 28.8k ones and more softmodems
- More phone adapters with automatic setup
- A DIY phone adapter: build your own from a cheap phone line (SLIC) board and a USB sound card
- A faster, more stable SoftV90
- Speaker and volume settings for hardware modems
- Updates from inside the app
- Reminders for events

Have a modem, phone adapter or old PC that isn't listed? Testers are welcome.

## Install

Ready-made packages come with the beta. For now, build it from source on Linux:

```sh
make -C dreamdial-core
dreamdial-core/build/dreamdial-gui
```

You need a C compiler, `make`, GTK 3 and WebKitGTK for the window, and `libusb-1.0` for the
Apple USB Modem. Run it as your normal user.

- **USB modems**: your user needs access to the modem. If DreamDial says "No permission to
  use the modem", the log tells you which group to join, or install
  [`dreamdial/60-dreampi-modems.rules`](dreamdial/60-dreampi-modems.rules) into
  `/etc/udev/rules.d/`.
- **Phone adapter (ATA)**: your PC's firewall must let in UDP 5060 and 40000-40001.

Windows packages come with the beta too.

## For developers

How the source is laid out, how to build, test and cross-build for Windows:
[`docs/DEVELOPING.md`](docs/DEVELOPING.md). How the engine works:
[`dreamdial-core/README.md`](dreamdial-core/README.md).

## Licence

Mozilla Public License 2.0 (see [`LICENSE`](LICENSE)). You can use DreamDial and SoftV90
in any project, open or closed; changes to DreamDial's own files must stay open.

DreamDial builds on DreamPi (MIT, © Luke Benstead), lwIP, mbedTLS and others; their
licences are listed in [`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md).
