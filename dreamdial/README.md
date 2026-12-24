# DreamDial

[DreamPi](https://github.com/Kazade/dreampi) for desktop: it gets a Dreamcast online from a normal
PC instead of a Raspberry Pi.

Based on [DreamPi](https://github.com/Kazade/dreampi) (MIT, © Luke Benstead) and
the packet-fix helpers by Jonas Karlsson (MIT), re-implemented in C.

The app is the C engine in `../dreamdial-core` (`dreamdial-core`, which answers calls,
and `dreamdial-gui`, the window). This folder holds the files they share: the interface
(`web/`), the game list (`games.json`), the udev rule for USB modems
(`60-dreampi-modems.rules`), the native windows (`native/`) and dial tone comparison
recordings (`dial-tone-samples/`). The old Python app is in `../archive/python-app`.

## Run

```sh
make -C dreamdial-core
make -C dreamdial/native dreamdial-web
dreamdial-core/build/dreamdial-gui
```

Run it as your normal user: it needs no admin rights, pppd or iptables.
Your user needs access to the modem: if it says "No permission to use the modem", the log
names the group to join (`uucp` on Arch, `dialout` on Debian/Ubuntu), or install
`60-dreampi-modems.rules`: it gives every USB modem (any `ttyACM*` / `ttyUSB*` port) and the
Apple USB Modem to the person logged in at the PC, and keeps ModemManager off the known
dial-up modems.

Modems: a USB voice modem (the ones DreamPi supports), the Apple USB Modem (the PC's
softmodem, SoftV90, answers; needs libusb-1.0 at build time), or a SIP phone adapter (ATA),
which powers the line on its own (no inducer needed) while the softmodem answers. With an adapter this PC's firewall must let in
UDP 5060 and 40000-40001.

`dreamdial-core --help` lists the engine's options. `../dreamdial-core/README.md` explains
how it works.

## VMU saves

While the Dreamcast is connected, open **`http://vmu`** in its web browser
(Planetweb or Dream Passport) to back up a save to the PC or put a stored one back on a VMU.
The app's **VMU Cloud** tab manages the same folder (`~/.local/share/dreamdial/vmu`, or `data` next to `DreamDial.exe` on Windows).
Saves are kept as `NAME.VMS` + `NAME.VMI`, the same layout as
[dreamcast-cloud-vmu](https://github.com/RobertDaleSmith/dreamcast-cloud-vmu)'s `uploads/`
folder. The browser upload decoding follows dreamcast-cloud-vmu (MIT, © Robert Dale Smith)
and [dreamuploader](https://github.com/ticky/dreamuploader) (MIT, by ticky).
