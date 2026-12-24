# DreamDial

**The Ultimate PC-DC Setup.**

DreamDial is [DreamPi](https://github.com/Kazade/dreampi) for desktop. It gets your Dreamcast
online through a dial-up modem, like DreamPi does, but on a Windows or Linux PC instead of a
Raspberry Pi.

The idea, the game fixes and the server redirects come from DreamPi, by Kazade and its
contributors. DreamDial puts them in a desktop app, and adds support for phone adapters (ATA) and
the Apple USB Modem. It's a separate project: please report DreamDial problems here, not to
DreamPi.

![DreamDial's Home screen during a call](docs/screenshots/home.png)

## Install

DreamDial is in **beta**. Get it from the
[releases page](https://github.com/xreel9000/dreamdial/releases):

| System | Download |
|---|---|
| **Windows 10 and 11** | `DreamDial-win64.zip` |
| **Linux** (64-bit) | `DreamDial-linux-x86_64.AppImage`, or the `.tar.gz` if it doesn't start |
| **Windows XP** (experimental) | `DreamDial-xp.zip`, or the smaller `DreamDial-xp-lite.zip` with only the Lite app |

**Windows**: extract the whole zip, then open `DreamDial.exe`. Windows may say it protected your
PC, because the program isn't signed: choose **More info**, then **Run anyway**. If the firewall
asks about DreamDial, allow it: a phone adapter needs it.

**Linux**: make the AppImage executable and open it. To use a USB modem, run this once, then plug
the modem back in:

```sh
./DreamDial-linux-x86_64.AppImage --install-modem-rule
```

It needs glibc 2.29 or later (such as Ubuntu 20.04), GTK 3 and WebKitGTK. Without WebKitGTK,
DreamDial opens as the Lite app. For a phone adapter, allow UDP ports 5060 and 40000-40001 in
your firewall.

## Your first call

1. The first-time setup shows what to plug in and checks your modem or phone adapter.
2. On the Dreamcast, use any phone number and any user name except "dream", and turn on
   **blind dial**. Leave DNS at 0.0.0.0.
3. Press **Start** in DreamDial, then connect from the Dreamcast.

**Never connect this wiring to a real phone line or wall jack.**

## Features

**Playing online**

- **DreamPi's game fixes and server redirects**: GameSpy games, NBA 2K2, Planet Ring and its voice
  chat, and replacement servers
- **DCNet**: a switch for games on DCNet, such as Marvel vs. Capcom 2 and Power Stone 2
- **Port forwarding** for peer-to-peer games, automatic if your router supports UPnP
- **Sega Saturn NetLink**: player to player or on a game server (no XBAND)
- **Download shaper** (experimental): less lag when something is downloading

**In the app**

- **First-time setup** with photos and a modem check
- **Home**: call status, speed, current game, live log and who's on Dreamcast Now
- **Dreamcast Now**: show up while you play, with your own name and picture. You can keep the ID
  of your DreamPi, or use the same one on several PCs.
- **My play**: play time per game, by month or as a list, and your friends
- **Games**: online Dreamcast games and who's playing
- **Events**: game nights from Dreamcast Live and Dreamcast Junkyard, in your time zone
- **News** from Dreamcast sites
- **Sylverant**: Phantasy Star Online server status, quests, commands and account
- **VMU Cloud**: back up and restore saves from the Dreamcast's browser at **`http://vmu`**. In
  the app, add saves or whole VMUs, move saves between VMUs and download them.

**Modem and sound**

- **Modem sounds** through the PC speakers, for the handshake or the whole call
- **Dial tones** for North America, the UK, Europe, France and Japan, or none (blind dial)
- **Phone adapter setup**: finds the adapter, sets it up, and can undo its changes
- **Logs** of every call, with optional line recordings for troubleshooting

**Look**

- **Themes**: Console, 98, System Menu, Night and Colors, in orange or PAL blue
- **VMU pictures**: 2D drawings or real photos
- **Lite**: a lighter version of the app that doesn't use a browser, ideal for older PCs

| VMU Cloud | Inside a VMU |
|---|---|
| ![VMU Cloud](docs/screenshots/vmu-cloud.png) | ![The saves on a VMU](docs/screenshots/vmu-saves.png) |

| My play | Phone adapter |
|---|---|
| ![My play](docs/screenshots/my-play.png) | ![Phone adapter settings](docs/screenshots/phone-adapter.png) |

![The Lite app](docs/screenshots/lite.png)

*Lite, on Windows.* Names and avatars were changed in these pictures. 2D VMU drawings by
**DecyGenus**.

## Supported hardware

| | Line voltage inducer | Speed | Works on |
|---|---|---|---|
| **USB, PCI or serial voice modem** | 9 V for most modems | Up to 33.6k | Linux, Windows |
| **Phone adapter (ATA)** with SIP (experimental) | Not needed | 33.6k, up to 56k in Settings | Linux, Windows |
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
tested on real hardware. A DIY phone adapter made with a SLIC chip and a USB sound card should
also be possible.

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
- Discord status: show the game you're playing
- Updates from inside the app
- Event reminders

### Not tested on real hardware yet

- DCNet and the Sega Saturn, and Dreamcasts with a 33.6k (V.34) modem, such as Japanese ones
- The phone adapters marked "not tested yet" above

Testers are welcome, especially with these or with hardware that isn't listed. If something
doesn't work, [open an issue](https://github.com/xreel9000/dreamdial/issues) with your modem or
adapter and the log from that call.

## Your settings and saves

- **Windows and XP**: everything is in the `data` folder next to `DreamDial.exe`. To move to a
  new version, copy that folder into it. Without a `data` folder, DreamDial uses
  `%LOCALAPPDATA%\DreamDial` (`%APPDATA%\DreamDial` on XP).
- **Linux**: settings are in `~/.config/dreamdial`, VMU saves in `~/.local/share/dreamdial/vmu`
  and logs in `~/.local/state/dreamdial/logs`. New versions find them there.

## Build from source

On Linux, with a C compiler, `make`, GTK 3, WebKitGTK and `libusb-1.0` (for the Apple USB Modem):

```sh
make -C dreamdial-core
dreamdial-core/build/dreamdial-gui
```

Run it as your normal user. If DreamDial says "No permission to use the modem", copy
[`dreamdial/60-dreampi-modems.rules`](dreamdial/60-dreampi-modems.rules) to `/etc/udev/rules.d/`
and plug the modem back in.

## For developers

- [Building, testing and source layout](docs/DEVELOPING.md)
- [How the engine works](dreamdial-core/README.md)

## Licence

Mozilla Public License 2.0 (see [`LICENSE`](LICENSE)). You can use DreamDial and SoftV90
in any project, open or closed; changes to DreamDial's own files must stay open.

DreamDial builds on DreamPi (MIT, © Luke Benstead), lwIP, mbedTLS and others; their
licences are listed in [`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md).
