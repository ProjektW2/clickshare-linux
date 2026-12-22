# ClickShare on Linux

Share your **Linux desktop and audio** to a Barco ClickShare room system with a
**ClickShare Button** (USB dongle). Barco ships the ClickShare app for Windows
and macOS only; this project makes the Windows app work under Wine.

> 🇩🇪 Deutsche Fassung: [README.de.md](README.de.md)

| | Status |
|---|---|
| Button detected, pairing with the room | ✅ |
| Desktop video on the room display | ✅ (via the included shim) |
| Audio in the room | ✅ |
| Window sharing (single window) | ❓ untested (thumbnail stays black) |
| Wayland (screen capture through the desktop portal) | ✅ desktop video, see below |
| Tested on | Pop!_OS 22.04, GNOME on **X11**, Wine 11.0 (WineHQ), ClickShare app 4.36.0, Button USB ID `0600:00ce` |
| | Ubuntu 24.04, GNOME 46 on **Wayland**, Wine 11.0 (soda runner in the Bottles Flatpak), ClickShare app 4.52.0, Button USB ID `0600:00ce` |

Wayland capture comes from a fork of this project.
The fork tested it on Ubuntu 24.04 with GNOME 46 on Wayland and app 4.52.0,
with a Rust capture helper and Wine inside Bottles. This repository has a
port of that work to C and POSIX sh. The port showed the desktop on the room
display in the Wayland setup of the table. Audio in the room, a second
monitor and fractional scaling are not tested on Wayland. Reports are
welcome.

> **Disclaimer:** This is an unofficial community project. It is not affiliated
> with, endorsed by or supported by Barco. "ClickShare" and "Barco" are
> trademarks of Barco N.V. This repository contains **no Barco software**; you
> need your own copy of the ClickShare app installer.

---

## Contents

- [How it works](#how-it-works)
- [Requirements](#requirements)
- [Installation](#installation)
- [Usage](#usage)
- [Troubleshooting](#troubleshooting)
- [Limitations](#limitations)
- [Uninstall](#uninstall)
- [Technical details](docs/TECHNICAL.md)
- [License](#license)

---

## How it works

```
 Linux desktop (X11: GDI BitBlt in Wine; Wayland: portal → capture-helper → /dev/shm)
        │
        ▼
 ┌───────────────────┐   DuplicateOutput()   ┌────────────────────────────┐
 │ csdup.dll (shim)  │◀─────────────────────│ clickshare_native.exe      │
 │ fake IDXGIOutput- │──── D3D11 texture ──▶│ (ClickShare app, Wine 11)  │
 │ Duplication       │                       └──────────────┬─────────────┘
 └───────────────────┘                     HID (hidraw)     │ video stream
                                                            ▼
 PipeWire/PulseAudio ── USB audio ─────────────▶ ClickShare Button ── Wi-Fi ──▶ Base unit ──▶ room display
```

1. **The ClickShare app** (`clickshare_native.exe`) is a native Qt/C++ Windows
   program. It is extracted from Barco's `ClickShare_Setup.exe` directly. This
   skips the Squirrel installer, which needs the full .NET Framework and does
   not work under Wine.
2. **Wine 11** gives the app access to the Button's HID interfaces through
   `hidraw`. A udev rule grants your user the necessary permissions.
3. **Screen capture:** the app captures the desktop only through *DXGI Desktop
   Duplication* (`IDXGIOutput1::DuplicateOutput`). Wine has no implementation
   of it, so the room display stays black. The small shim DLL `csdup.dll`
   provides it and uploads each frame into a D3D11 texture for the app. It
   takes the frames from one of two sources:
   - **Wayland:** `build/capture-helper`, a small C program, asks the desktop
     portal for the screen and writes each frame into the shared-memory file
     `/dev/shm/clickshare-capture`. The shim reads that file.
   - **X11, or no helper running:** the shim grabs the screen with GDI
     `BitBlt` (which works in Wine) and draws the mouse cursor.

   [draal](https://github.com/aeoncl/draal) starts the app and adds the shim to
   its import table, so the shim loads together with the app.
4. **Audio:** the Button is also a USB sound card. While a share runs, it
   forwards everything played to it into the room. The launcher makes it the
   default audio output.

Full write-up of the analysis: [docs/TECHNICAL.md](docs/TECHNICAL.md).

---

## Requirements

- A **ClickShare Button** that connects to a ClickShare base unit. Tested with a
  Button that enumerates as `0600:00ce` (Barco ClickShare), together with a
  room camera (`0600:0114`).
- `ClickShare_Setup.exe`, the Windows ClickShare app installer (see
  [Installation, step 3](#3-get-clickshare_setupexe)).
- Linux with an **X11 session**, or a **Wayland session** with
  `xdg-desktop-portal` and a ScreenCast backend (GNOME:
  `xdg-desktop-portal-gnome`, KDE: `xdg-desktop-portal-kde`) and PipeWire.
  On Wayland the capture helper is built from C source. Install its build
  packages before the setup (Debian/Ubuntu names):
  `build-essential pkg-config libdbus-1-dev libpipewire-0.3-dev`. At run time
  it needs `libdbus-1-3` and `libpipewire-0.3-0`, which a desktop with
  PipeWire already has.
- **Wine ≥ 9** (tested: 11.0). Ubuntu 22.04's Wine 6.0 is **too old**: the app
  crashes on start.
- `python3` (for the setup), `curl`, `pactl` (PipeWire or PulseAudio), optionally `7z` (`p7zip-full`).
- Root access once, for the udev rule (and for Wine if you need to install it).

Lines starting with `sudo` need root.

---

## Installation

### 1. Wine

Check your version:

```sh
wine --version
```

If Wine is older than 9, install the current WineHQ build. On Ubuntu and
derivatives such as Pop!_OS or Mint:

```sh
sudo sh scripts/install-winehq.sh
```

For other distributions, see the
[WineHQ download page](https://gitlab.winehq.org/wine/wine/-/wikis/Download).

### 2. USB permissions (udev)

Wine needs read/write access to the Button's USB and HID device nodes:

```sh
sudo sh scripts/install-udev-rule.sh
```

The rule [`udev/70-clickshare.rules`](udev/70-clickshare.rules) tags all Barco
devices (vendor ID `0600`) with `uaccess`. Only the user logged in at the seat
gets access. **Unplug and re-plug the Button afterwards.**

Verify:

```sh
getfacl /dev/hidraw* 2>/dev/null | grep -B3 "user:$USER"
```

### 3. Get `ClickShare_Setup.exe`

You need the Windows installer of the ClickShare app (tested: 4.36.0). Options:

- Download *ClickShare App for Windows* from Barco's website (barco.com →
  ClickShare → Apps / Downloads).
- Or plug in the Button and run the launcher it contains under Wine:
  `wine /media/$USER/ClickShare/ClickShare_for_Windows.exe`. Accept the EULA
  and click *Install*. The launcher downloads `ClickShare_Setup.exe` to
  `~/Downloads`. **Cancel** the following .NET installation: it hangs under
  Wine, and it is not needed.

### 4. Setup

```sh
sh scripts/setup.sh ~/Downloads/ClickShare_Setup.exe
```

The script does three things:

1. It creates a dedicated Wine prefix in `~/.wine-clickshare`. You can change
   the location with `CLICKSHARE_PREFIX=...`. The Mono and Gecko prompts are
   suppressed.
2. It extracts the app into the prefix at
   `C:\users\<you>\AppData\Local\ClickShare\app-<version>\`, using
   [`scripts/extract-clickshare-app.py`](scripts/extract-clickshare-app.py).
3. It builds `build/csdup.dll` with
   [`scripts/build.sh`](scripts/build.sh). If no MinGW-w64 is installed, it
   downloads a pinned Zig toolchain into `.toolchain/`, which needs no root.
   It also downloads a pinned `draal.exe` into `build/` and checks its
   SHA-256. It then builds the Wayland capture helper `build/capture-helper`
   from [`helper/capture-helper.c`](helper/capture-helper.c). If the build
   packages from the requirements are missing, it prints a note and skips
   the helper. Run `sh scripts/build.sh` again after you installed them.

---

## Usage

1. Plug in the ClickShare Button.
2. Start:
   ```sh
   sh clickshare.sh
   ```
   The launcher does these things:
   - It copies `build/draal.exe`, `shim/draal.ini` and `build/csdup.dll` into
     the app directory, next to `clickshare_native.exe`, when they changed.
     A rebuilt shim is used at the next start without running setup again.
   - It sets the Button as the default audio output and moves running streams
     to it. It does this once, at start, so plug in the Button first. If the
     Button was plugged in a moment ago, the launcher waits up to 10 seconds
     for its audio device. Set `CLICKSHARE_NO_AUDIO=1` to skip this.
   - On Wayland it starts the capture helper. The first time, the system asks
     which screen to share. The helper remembers the choice in
     `~/.config/clickshare-linux/restore-token`.
   - It starts the ClickShare app through draal in the Wine prefix.
3. The app shows *Share to room*. Press the Button, or click **Desktop 1**, to
   start sharing. Stop and pause with the buttons on the thumbnail.
4. On X11 the launcher returns about two seconds after it starts the app. The
   app keeps running. On Wayland the launcher stays in the terminal while the
   app runs, because the capture helper must run as long as the app. When the
   app exits, the launcher stops the helper. Ctrl+C in the terminal stops the
   app and the helper. If you stop the screen share on the desktop, for
   example with the GNOME sharing indicator, the launcher closes the app,
   because later shares would get no picture. Run `clickshare.sh` again to
   share again.

Environment variables of `clickshare.sh`:

| Variable | Meaning |
|---|---|
| `CLICKSHARE_PREFIX` | Wine prefix (default `~/.wine-clickshare`). `setup.sh` reads it too. |
| `CLICKSHARE_NO_AUDIO` | `1` leaves the audio output unchanged. |
| `CLICKSHARE_TRACE` | `1` logs frame rates: the shim in `csdup.log` every 5 seconds, the capture helper on stderr. |
| `CSDUP_CAPTURE` | Path of the shared-memory file (default `/dev/shm/clickshare-capture`). |

When you are done, switch the audio output back to your speakers, for example
in *Settings → Sound*. If you don't, sound keeps going to the Button.

**Optional desktop entry** (`~/.local/share/applications/clickshare.desktop`):

```ini
[Desktop Entry]
Name=ClickShare (Wine)
Exec=sh /path/to/this/repo/clickshare.sh
Icon=video-display
Type=Application
Categories=Network;
```

---

## Troubleshooting

| Symptom | Cause / fix |
|---|---|
| App says *"connect a ClickShare Button"* | No HID access. Check the udev rule (step 2), re-plug the Button, and restart with `wineserver -k`. |
| Room shows the ClickShare frame but the **picture is black** | The shim is not loaded. Look at `C:\csdup.log` in the prefix (`$WINEPREFIX/drive_c/csdup.log`): it must contain `patched DuplicateOutput` and `duplication created`. Start the app only via `clickshare.sh`. If the log has no `patched` line, read draal's log (below). |
| Picture is black or shows only Wine windows on **Wayland** | The shim fell back to GDI. `csdup.log` shows `no shm source (err N), using GDI` instead of `shm source WxH ...`. `err 2`: the capture helper is not running. Read its messages in the terminal (`capture-helper: ...`): dialog cancelled or portal missing. If the launcher prints `capture helper not built`, install the build packages and run `sh scripts/build.sh`. `err 13`: the file exists but its header is invalid. |
| The *share your screen* dialog appears at every start | The portal is older than version 4 and cannot remember the choice. |
| **No sound** in the room | The default output is not the Button. Check with `pactl get-default-sink`, which should name `…Barco_ClickShare…`. The sink name changes after re-plugging. Audio is only forwarded while sharing. |
| App crashes on start (`RoGetActivationFactory`, `c0000005`) | Wine is too old. Install Wine ≥ 9 (step 1). |
| `.NET Framework Initialization Error` dialog | Harmless. Click OK. It appears when a prefix is created without Mono. |
| `.NET` installer hangs at *"netfx_Full_LDR.mzz"* | You ran `ClickShare_Setup.exe` directly. Don't: use `scripts/setup.sh`. Kill it with `wineserver -k`. |
| App does not see the Button although the HID rule works | Make sure the prefix was created with the current Wine (`wineboot -u` is not enough after an aborted .NET install). Re-create the prefix. |

**Logs:**

- App: `$WINEPREFIX/drive_c/users/$USER/AppData/Local/Barco/ClickShare App/clickshare.log`
- Shim: `$WINEPREFIX/drive_c/csdup.log`
- draal: `$WINEPREFIX/drive_c/users/$USER/AppData/Roaming/Draal/draal-clickshare_native.exe.log`
- Capture helper: the terminal that runs `clickshare.sh`
- Wine: `WINEDEBUG=err,+hid sh clickshare.sh`

---

## Limitations

- **Wayland is not yet tested with this repository's helper** (see the status
  table). Without the helper, Wine's GDI capture only sees X11/XWayland
  windows, so you would share a black or partial desktop.
- On Wayland the helper captures one monitor, the one you pick in the portal
  dialog.
- **Window sharing** (*share a single window*) uses a different capture path
  (`PrintWindow`). The shim does not cover it, and it is untested; its thumbnail
  stays black in the app. Use desktop sharing.
- **~30 fps, CPU-based capture.** Frames are copied via GDI, or from shared
  memory on Wayland, and uploaded to the GPU. That is fine for slides and
  documents, but not ideal for video.
- **Dirty-rect / move-rect optimisation is not implemented.** Every frame is a
  full frame.
- Tested with a single monitor. The shim duplicates whatever output the app
  requests, but multi-monitor setups are untested.
- Features that need .NET (calendar/Outlook integration, `ClickShare.exe`
  wrapper) and auto-update are not available.
- Network-only sharing (without a Button) needs the base unit to be reachable
  on your network. This is untested, because the test network isolated clients.

---

## Uninstall

```sh
rm -rf ~/.wine-clickshare             # Wine prefix incl. ClickShare app
rm -rf ~/.config/clickshare-linux     # Wayland screen-sharing permission token
sudo rm /etc/udev/rules.d/70-clickshare.rules && sudo udevadm control --reload
rm -rf build .toolchain               # build artefacts in this repo
```

---

## Repository layout

```
clickshare.sh                     launcher (audio routing, capture helper on Wayland, app start)
shim/csdup.c                      DXGI Desktop Duplication implementation (shared memory or GDI → D3D11)
shim/draal.ini                    configuration of draal, which starts the app with csdup.dll in its import table
helper/capture-helper.c           Wayland screen capture through the desktop portal into shared memory
scripts/setup.sh                  one-time setup (prefix, app extraction, build)
scripts/build.sh                  builds the shim (MinGW-w64 or auto-downloaded Zig) and the capture helper (host cc)
scripts/extract-clickshare-app.py unpacks the app from ClickShare_Setup.exe
scripts/test-launcher.sh          checks clickshare.sh against stubbed wine, wineserver, pactl and helper
scripts/read-capture.py           checks the helper's shared-memory file and saves one frame as PNG
scripts/install-udev-rule.sh      installs udev/70-clickshare.rules
scripts/install-winehq.sh         installs current Wine from WineHQ (Ubuntu family)
udev/70-clickshare.rules          device permissions for Barco USB devices
docs/TECHNICAL.md                 detailed analysis and design notes
```

---

## Contributing

Reports from other distributions, Button models (`lsusb | grep 0600`), app
versions and Wayland sessions are very welcome. Please include your Wine
version, the app log and `csdup.log`.

## License

The code in this repository is released under the [MIT License](LICENSE).
The ClickShare software is proprietary software by Barco N.V. and is **not**
covered by this license. Using it is subject to Barco's EULA.

The build downloads `draal-win32.exe` of
[draal](https://github.com/aeoncl/draal) release 1.1.0, MIT License. It
statically links [Microsoft Detours](https://github.com/microsoft/Detours),
also MIT License. The repository does not contain it.
