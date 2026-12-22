# DreamDial

**A V.90 dial-up ISP for your Dreamcast and retro PCs. DreamPi for the desktop, and more.**

DreamDial turns a normal Linux or Windows PC into the internet provider at the other end of
the phone line. Your Dreamcast (or an old PC with a dial-up modem) calls it, DreamDial
answers, and shares your PC's internet connection with it. Your PC keeps working normally
while it runs, and it needs no admin rights.

Where DreamPi uses a USB modem, so both ends of the call are analog and speeds stop around
33.6k, DreamDial can also answer as the *digital* end of the call, like the modem banks of
real ISPs did. That is what makes true 56k-class (V.90) downstream possible. The softmodem
that does it, **SoftV90**, is built into DreamDial.

## What you can connect with

- **A SIP phone adapter (ATA)**, like the Cisco SPA112. It powers the phone line on its
  own (no line voltage inducer needed) and DreamDial's softmodem answers the call, so it
  replaces the modem *and* the inducer. DreamDial can set up a Cisco SPA112 for you.
- **The Apple USB Modem**, with the softmodem answering through it.
- **A USB voice modem**, the same ones DreamPi supports.

## Features

- **Home**: the call at a glance on a little LCD: status, connection speed, the game being
  played, and a live log of what's happening.
- **Games & Events**
  - **My play**: your own play time per game, by month or as a list, with cover art.
  - **Games**: the Dreamcast online games list, with who's playing right now (Dreamcast Now).
  - **Events**: the community's game nights, so you know when people are online.
- **VMU Cloud**: back up your saves to the PC. On the Dreamcast, open **`http://vmu`** in
  the web browser (Planetweb or Dream Passport) to upload a save or put one back on a VMU;
  the app's VMU tab manages the same saves.
- **Sylverant**: Phantasy Star Online server status.
- **Settings**: phone adapter setup, call options, log styles and themes (Console, Classic,
  System Menu, Midnight, Colors).
- **DreamPi's extras**, built in: the server redirects and game fixes that keep games
  working, port forwarding for games that need it, and Dreamcast Now.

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
- **Phone adapter**: your PC's firewall must let in UDP 5060 and 40000-40001.

Windows builds (7, 10, 11; XP experimental) are on the way.

## For developers

How the source is laid out, how to build, test and cross-build for Windows:
[`docs/DEVELOPING.md`](docs/DEVELOPING.md). How the engine works:
[`dreamdial-core/README.md`](dreamdial-core/README.md).

## Licence

Mozilla Public License 2.0 (see [`LICENSE`](LICENSE)). You can use DreamDial and SoftV90
in any project, open or closed; changes to DreamDial's own files must stay open.

DreamDial builds on DreamPi (MIT, © Luke Benstead), lwIP, mbedTLS and others; their
licences are listed in [`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md).
