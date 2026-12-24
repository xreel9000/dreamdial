# DreamDial

**The Ultimate PC-DC Setup.** Get your Dreamcast online with the PC you already have.

Plug the Dreamcast into a modem or a phone adapter, press **Start**, and dial. DreamDial
answers the call and shares your PC's internet connection.

DreamDial is based on [DreamPi](https://github.com/Kazade/dreampi) and supports the same
servers, game fixes and modems, without the Raspberry Pi. It also works with old PCs that
have a dial-up modem.

## Features

- **First-time setup** with wiring diagrams and modem detection
- **Home** screen with call status, speed, current game, live log and Dreamcast Now
- **My play**: play time per game, by month or as a list
- **Games**: online Dreamcast games and who's playing
- **Events**: community game nights on a calendar
- **News** from Dreamcast sites
- **VMU Cloud**: back up and restore VMU saves in the app, or at **`http://vmu`** on the Dreamcast
- **Sylverant**: Phantasy Star Online server status
- **Sega Saturn NetLink** games, player to player or on a game server (new, not tested on a real Saturn yet; no XBAND)
- **Dreamcast Now and Discord** status
- **Game fixes, server redirects and port forwarding**
- **Themes**: Console, 98, System Menu, Night and Colors, in orange or PAL blue
- **Retro**: a lighter version of the app that doesn't use a browser, ideal for older PCs

## Supported hardware

| | Line voltage inducer | Speed | Works on |
|---|---|---|---|
| **USB, PCI or serial voice modem** | 9 V for most modems | Up to 33.6k | Linux, Windows |
| **Phone adapter (ATA)** with SIP (experimental) | Not needed | Up to 56k, around 40k on average | Linux, Windows |
| **Apple USB Modem** with SoftV90 | 22-23 V | Up to 56k, around 40k on average | Linux |
| **Apple USB Modem** with its original driver (experimental) | 22-23 V | Up to 33.6k | Windows XP |

A hardware modem is the most reliable option. A phone adapter can have up to double the ping of
a modem: around 215 ms instead of 110-155 ms in our tests.

Automatic setup for phone adapters:

- **Tested**: Cisco SPA112 (the SPA122 uses the same setup)
- **Not tested yet**: Cisco ATA 191 and 192, Linksys PAP2T, SPA2102 and SPA3102, Grandstream
  HT801 V2 and HT802 V2

Other SIP adapters can be set up by hand with the guide in the app.

## SoftV90

SoftV90 is DreamDial's own softmodem driver. Calls between two regular modems are limited to
V.34 speeds, up to 33.6k. By replacing the original driver, SoftV90 lets a softmodem answer
like a real dial-up ISP, with true V.90 (56k) support.

It currently supports:

- Phone adapters (ATA) on Linux and Windows
- The Apple USB Modem on Linux. On Windows, it uses its original driver for now, up to 33.6k.

On Windows, softmodems that use their own driver are experimental, since each driver can behave
differently. More softmodems will be added over time. Each chip works differently and has to be
tested on real hardware. A DIY phone
adapter made with a SLIC chip and a USB sound card should also be possible.

SoftV90 is still in development. Some calls may slow down or retrain.

## DreamDial for all

| System | Status |
|---|---|
| Linux | ✅ Supported |
| Windows 10 and 11 | 🧪 Needs more testing |
| Windows 7 | 🧪 Not tested yet |
| Windows XP | 🧪 Experimental |
| Windows 98 | 🗓️ Planned |
| MS-DOS | 🗓️ Planned |
| PlayStation 2 | 🗓️ Planned |
| Android | 💭 Maybe |

Also planned:

- More modems, including 28.8k models and other softmodems
- More phone adapters with automatic setup
- A DIY phone adapter
- A faster, more stable SoftV90
- Speaker and volume settings for hardware modems
- Updates from inside the app
- Event reminders

Testers are welcome, especially with hardware that isn't listed here.

## Install

Downloads are on the [releases page](https://github.com/xreel9000/dreamdial/releases).

- **Windows 10 and 11**: extract `DreamDial-win64.zip` and open DreamDial.
- **Windows XP** (experimental): `DreamDial-xp.zip`, or the smaller `DreamDial-xp-retro.zip` with
  only the Retro app.
- **Linux** (64-bit, glibc 2.29 or later, such as Ubuntu 20.04): make
  `DreamDial-linux-x86_64.AppImage` executable and open it. If it doesn't start, use
  `DreamDial-linux-x86_64.tar.gz`. The window needs GTK 3 and WebKitGTK; without WebKitGTK,
  DreamDial opens as the Retro app.

To use a USB modem on Linux, run this once, then plug the modem back in:

```sh
./DreamDial-linux-x86_64.AppImage --install-modem-rule
```

To build from source on Linux:

```sh
make -C dreamdial-core
dreamdial-core/build/dreamdial-gui
```

You need a C compiler, `make`, GTK 3 and WebKitGTK for the window, and `libusb-1.0` for the
Apple USB Modem. Run it as your normal user.

- **USB modems, when built from source**: if DreamDial says "No permission to use the modem", copy
  [`dreamdial/60-dreampi-modems.rules`](dreamdial/60-dreampi-modems.rules) to
  `/etc/udev/rules.d/` and plug the modem back in.
- **Phone adapter (ATA)**: allow UDP ports 5060 and 40000-40001 in your firewall.

### Your settings and saves

- **Windows and XP**: everything is in the `data` folder next to `DreamDial.exe`. To move to a
  new version, copy that folder into it. Without a `data` folder, DreamDial uses
  `%LOCALAPPDATA%\DreamDial` (`%APPDATA%\DreamDial` on XP).
- **Linux**: settings are in `~/.config/dreamdial`, VMU saves in `~/.local/share/dreamdial/vmu`
  and logs in `~/.local/state/dreamdial/logs`. New versions find them there.

## For developers

- [Building, testing and source layout](docs/DEVELOPING.md)
- [How the engine works](dreamdial-core/README.md)

## Licence

Mozilla Public License 2.0 (see [`LICENSE`](LICENSE)). You can use DreamDial and SoftV90
in any project, open or closed; changes to DreamDial's own files must stay open.

DreamDial builds on DreamPi (MIT, © Luke Benstead), lwIP, mbedTLS and others; their
licences are listed in [`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md).
