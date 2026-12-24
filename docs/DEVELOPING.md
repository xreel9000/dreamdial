# Developing DreamDial

How the source is laid out and how to build and test it. The engine itself is explained in
[`dreamdial-core/README.md`](../dreamdial-core/README.md).

## Folders

| Folder | What |
|---|---|
| `dreamdial-core/` | the app, in C: `dreamdial-core` (the engine that answers calls) and `dreamdial-gui` (the window's backend). See its [README](../dreamdial-core/README.md) |
| `dreamdial/` | files the app uses: the interface (`web/`), the game list, the udev rule for USB modems, the native windows (`native/`: the Linux window and the Lite app, called "legacy" in the code), dial tone samples |
| `src/` | SoftV90 (C: `dsp/`, `modem/`, `api/`), built into `dreamdial-core`; plus the Python research code it grew from (`sim/` channel simulator, `hw/` line and capture tools) |
| `tests/` | pytest suite: SoftV90's signal processing, and a run of the C engine's own tests |
| `tools/` | `package/` and `xp-browser/` (the downloads), `modem-tools/` (small modem test programs), VMU art helpers |
| `docs/` | this page and the README's `screenshots/` |
| `reference/` | where to get the ITU-T specs and the DreamPi source we compare against |
| `archive/python-app/` | the first, Python version of the app; still runs, no longer maintained |

## Build and test

| Command | What |
|---|---|
| `make -C dreamdial-core` | build the app (Linux) |
| `make -C dreamdial/native dreamdial-web` | build the app's window (Linux) |
| `make -C dreamdial/native dreamdial-legacy` | build the Lite app (Linux; run `dreamdial/native/build-iup.sh` first) |
| `make -C dreamdial-core test` | the C tests, including the GUI end to end |
| `make -C dreamdial-core win` | cross-build both Windows versions (64- and 32-bit; needs `mingw-w64-gcc`) |
| `make -C dreamdial-core wintest` | the Windows tests, under Wine |
| `tools/package/package-win.sh` | the Windows 10/11 zip, in `dist/` |
| `tools/xp-browser/package-xp.sh` | the Windows XP zips (`--lite`: the small one) |
| `tools/package/package-linux.sh` | the Linux AppImage and tar.gz (needs docker or podman, and [appimagetool](https://github.com/AppImage/appimagetool/releases)) |
| `make -C dreamdial-core fuzz` | the fuzzers (clang + libFuzzer) |
| `make test` | the pytest suite (needs numpy, scipy, matplotlib) |
| `make rtline`, `make applemodem` | Apple USB Modem tools for the Python research code (need libusb-1.0) |
