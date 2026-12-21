# DreamDial

**Dreamcast dial-up from your PC.** DreamDial answers the Dreamcast's modem call and
shares the PC's internet connection with it, like DreamPi does on a Raspberry Pi, but
on a normal Linux or Windows PC, as your own user, with no pppd, iptables or admin rights.

It works with three kinds of line:

- a **USB voice modem** (the ones DreamPi supports);
- the **Apple USB Modem**, driven by **SoftV90**, our own V.90 software modem: the PC
  is the digital end of the call, like an ISP's modem bank, so the Dreamcast can
  connect at 56k-class speeds downstream;
- a **SIP phone adapter (ATA)** in place of the line voltage inducer.

While connected, the Dreamcast also gets a VMU save page (`http://vmu.local`),
Dreamcast Now, DreamPi's server redirects and game fixes, and game port forwarding.

## Run it

```sh
make -C dreamdial-core
dreamdial-core/build/dreamdial-gui
```

Modem permissions, the phone adapter's firewall ports and the VMU page are covered in
[`dreamdial/README.md`](dreamdial/README.md).

## Layout

| Folder | What |
|---|---|
| `dreamdial-core/` | the app, in C: `dreamdial-core` (the engine that answers calls) and `dreamdial-gui` (the window's backend). See its [README](dreamdial-core/README.md) |
| `dreamdial/` | files the app uses: the interface (`web/`), the game list, the udev rule for USB modems, the native windows, dial tone samples |
| `src/` | SoftV90 (C: `dsp/`, `modem/`, `api/`), built into `dreamdial-core`; plus the Python research code it grew from (`sim/` channel simulator, `hw/` line and capture tools) |
| `tests/` | pytest suite: SoftV90's signal processing, and a run of the C engine's own tests |
| `tools/` | `xp-browser/` (the Windows XP window), VMU art helpers |
| `docs/` | plans, design notes and mockups (`PLAN.md`, `ARCHITECTURE.md` and `HANDOFF.md` date from the start of the project) |
| `recordings/` | call recordings from real hardware, for comparing |
| `reference/` | ITU-T specs; how to fetch the DreamPi source we compare against |
| `archive/python-app/` | the first, Python version of the app; still runs, no longer maintained |

## Build and test

| Command | What |
|---|---|
| `make -C dreamdial-core` | build the app (Linux) |
| `make -C dreamdial-core test` | the C tests, including the GUI end to end |
| `make -C dreamdial-core win` | cross-build both Windows versions (64- and 32-bit; needs `mingw-w64-gcc`) |
| `make -C dreamdial-core wintest` | the Windows tests, under Wine |
| `make -C dreamdial-core fuzz` | the fuzzers (clang + libFuzzer) |
| `make test` | the pytest suite (needs numpy, scipy, matplotlib) |
| `make rtline`, `make applemodem` | Apple USB Modem tools for the Python research code (need libusb-1.0) |

## Licence

DreamDial builds on DreamPi (MIT, © Luke
Benstead), lwIP, mbedTLS and others; their licences are listed in
[`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md).
