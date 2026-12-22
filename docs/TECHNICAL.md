# Technical details

This document records how the ClickShare Button was made to work on Linux:
what the hardware exposes, which approaches failed and why, and how the
DXGI Desktop Duplication shim, the Wayland capture helper and the launcher
work. It is meant for people who want to debug,
extend or port this to other setups.

- [1. Hardware: what the Button exposes](#1-hardware-what-the-button-exposes)
- [2. Approaches that did not work](#2-approaches-that-did-not-work)
- [3. Getting the app to run under Wine](#3-getting-the-app-to-run-under-wine)
- [4. Device access: HID and USB in Wine](#4-device-access-hid-and-usb-in-wine)
- [5. The black screen: DXGI Desktop Duplication](#5-the-black-screen-dxgi-desktop-duplication)
- [6. The shim (`csdup.dll`)](#6-the-shim-csdupdll)
- [7. Injection (`draal.exe`)](#7-injection-draalexe)
- [8. Audio](#8-audio)
- [9. Wayland: portal capture helper and shared memory](#9-wayland-portal-capture-helper-and-shared-memory)
- [10. The launcher (`clickshare.sh`)](#10-the-launcher-clicksharesh)
- [11. Debugging reference](#11-debugging-reference)
- [12. Ideas for future work](#12-ideas-for-future-work)

---

## 1. Hardware: what the Button exposes

`lsusb` with the Button plugged in:

```
ID 0600:00ce Barco Display Systems ClickShare
ID 0600:0114 Barco Display Systems Room Camera
```

`0600:0114` appears in addition when the room supports *bring your own meeting*
(conference mode). It is a standard UVC camera (`/dev/video*`) and works
natively on Linux.

Interfaces of `0600:00ce` (`lsusb -v -d 0600:00ce`):

| Interface | Class | Purpose (observed) |
|---|---|---|
| 0 | 255/255 vendor-specific | bulk interface; purpose unknown (USB traffic was not traced) |
| 1 | HID | vendor usage page, 1025-byte reports; control and crypto channel (certificate exchange observed) |
| 2 | HID | vendor usage page, 1025-byte reports; data channel |
| 3 | Mass storage (SCSI) | read-only CD-ROM image, label `ClickShare`: Windows/macOS launcher, EULA links |
| 4 | HID | vendor usage page, 1025-byte reports |
| 5–7 | USB Audio Class 1 | stereo playback device ("ClickShare"), appears as a PipeWire/ALSA sink |

On Linux the kernel binds `usbhid` (→ `/dev/hidrawN`, root-only by default),
`usb-storage` (→ `/dev/sr0`, automounted) and `snd-usb-audio` (→ sink
`alsa_output.usb-Barco_ClickShare_<serial>-<port>.analog-stereo`).

The CD-ROM only contains `ClickShare_for_Windows.exe` (a UPX-packed launcher)
and `ClickShare_for_MacOSX.app`. There is no Linux client.

## 2. Approaches that did not work

| Approach | Result |
|---|---|
| Audio only (set the Button as default sink) | The sink accepts audio, but nothing is heard in the room. The Button forwards audio **only while an app share session is active**. |
| Miracast via GNOME Network Displays | The Wi-Fi chip in the test laptop (Realtek 8822CE, `rtw88`) supports no P2P/Wi-Fi Direct modes (`iw list`: no `P2P-client`/`P2P-GO`). Miracast-over-Infrastructure and Google Cast found nothing: `avahi-browse -a` showed no services on the (client-isolated) eduroam network. |
| Launcher from the Button under Wine 6.0 | Runs and shows its EULA, then insists on installing the full app (`ClickShare_Setup.exe`). |
| `ClickShare_Setup.exe` under Wine | Squirrel installer → `Update.exe` needs .NET Framework 4.x → Microsoft's .NET web installer (BITS download) hangs at `netfx_Full_LDR.mzz`. It cannot be cancelled from the UI and must be killed with `wineserver -k`. |
| `clickshare_native.exe` under Wine 6.0 | Crashes immediately: `RoGetActivationFactory Failed to find library` → access violation `c0000005`. Wine 6.0 lacks the needed WinRT pieces. |

## 3. Getting the app to run under Wine

### Extracting the app from the Squirrel installer

`ClickShare_Setup.exe` (≈ 92 MB, PE32) carries a ZIP archive in a PE resource:

```
ClickShare-4.36.0-b11-full.nupkg   88 MB   (NuGet package = ZIP)
RELEASES
setupIcon.ico
Update.exe                          Squirrel updater (.NET)
```

Neither `7z` nor Python's `zipfile` open the EXE directly, because the
Authenticode signature follows the archive. `extract-clickshare-app.py`
therefore searches for the first local file header (`PK\x03\x04`) whose name
is the `.nupkg` or `RELEASES`, then for the following end-of-central-directory
record, and opens exactly that slice. The app lives in the `.nupkg` under
`lib/net45/`:

| File | Kind | Notes |
|---|---|---|
| `clickshare_native.exe` | PE32, native (Qt 5/QML, C++) | **the actual app**, needs no .NET |
| `ClickShare.exe` | PE32, .NET | thin wrapper/launcher; not needed |
| `PresentSense.exe`, `calendarreader*.exe` | native | optional features |
| `WebComponent.7z` | Electron bundle | embedded web UI parts; unpacked when `7z` is available |
| `*_ExecutionStub.exe` | Squirrel stubs | unused |

Squirrel would install to `%LOCALAPPDATA%\ClickShare\app-<version>\`. The
script uses the same layout.

### Wine version and prefix

- **Wine 11.0** (WineHQ stable) runs `clickshare_native.exe`. The Qt Quick UI
  renders through D3D11 (wined3d). The `libEGL.so.1` missing message is
  harmless.
- Use a **fresh prefix** created by the new Wine. A prefix that went through the
  aborted .NET installation under Wine 6 lost the `wineusb` service registration
  (see [§4](#4-device-access-hid-and-usb-in-wine)), and `wineboot -u` then
  blocked on a modal `.NET Framework Initialization Error` dialog.
- `WINEDLLOVERRIDES="mscoree,mshtml="` suppresses the Mono/Gecko install
  prompts. The app needs neither.

## 4. Device access: HID and USB in Wine

### Permissions

By default `/dev/hidraw*` is `crw------- root root` and the USB device nodes
are `crw-rw-r-- root root`. The udev rule tags the Barco devices with `uaccess`,
which makes systemd-logind add an ACL for the active seat user:

```
SUBSYSTEM=="usb", ATTR{idVendor}=="0600", TAG+="uaccess"
KERNEL=="hidraw*", ATTRS{idVendor}=="0600", TAG+="uaccess"
```

### How the app finds the Button

Import and string analysis of `clickshare_native.exe` show:

- `SetupDiGetClassDevs` / `SetupDiEnumDeviceInterfaces` on the HID class GUID
  `{4d1e55b2-f16f-11cf-88cb-001111000030}`, then `HidD_GetAttributes`
  (VID `0x0600`), `HidD_GetPreparsedData`/`HidP_GetCaps`,
  `HidD_Get/SetFeature` and plain `ReadFile`/`WriteFile` on 1024-byte reports.
- `GetLogicalDrives` + `GetVolumeInformationW` (the `ClickShare` CD-ROM volume;
  Wine maps it to `D:` automatically via udisks).

Wine's `winebus.sys` (udev backend) exposes the hidraw nodes as
`HID\VID_0600&PID_00CE&MI_01|02|04`. With access granted, `+hid` traces show the
app writing 1024-byte output reports and receiving input reports that contain
an X.509 chain (`Barco … Root Certificate`, `Kortrijk`). This is the Button
pairing/authentication, and it works unmodified under Wine.

`wineusb.sys` (libusb backend) additionally exposes all interfaces including
the vendor bulk interface 0 (`USB\VID_0600&PID_00CE&MI_00`). In the broken
prefix the `wineusb` service was missing. In a fresh Wine 11 prefix it is
present. Whether the app uses interface 0 was not traced; HID access alone
was enough for pairing, and video reached the room in the working setup.

## 5. The black screen: DXGI Desktop Duplication

Once paired, the room display showed the ClickShare frame with a black picture,
while the app's own thumbnail of *Desktop 1* was correct. The app log
(`AppData/Local/Barco/ClickShare App/clickshare.log`) gives the reason:

```
[DXGIDesktopCapture::initDXGI] Duplicate output error: -2147467263   (0x80004001 E_NOTIMPL)
[upserver::VideoSourceNode::setup] open failed
[upserver::VideoMixedStream::startPipeline] source start failed
```

Wine's `dxgi.dll` implements `IDXGIOutput1::DuplicateOutput` and
`IDXGIOutput5::DuplicateOutput1` as stubs only (`… stub!`, `E_NOTIMPL`),
including Wine 11.0. The app has no alternative desktop capture backend. Its
only desktop grabber is `DXGIDesktopCapture` (a `PrintWindowCapture` class also
exists, presumably for single windows). The thumbnail is produced via GDI, which is why it looked
fine.

## 6. The shim (`csdup.dll`)

Source: [`shim/csdup.c`](../shim/csdup.c). It is about 600 lines of C, built
as a 32-bit DLL because the app is 32-bit.

### Hooking

All `IDXGIOutput` objects created by Wine's `dxgi.dll` share one static vtable
(`dxgi_output_vtbl`, implementing up to `IDXGIOutput6`). draal adds the DLL
to the app's import table ([§7](#7-injection-draalexe)), so `DllMain` runs
under the loader lock while the process starts. It only pins the module and
starts a worker thread. The worker thread does the following:

1. `CreateDXGIFactory1` → `EnumAdapters1(0)` → `EnumOutputs(0)`.
2. `QueryInterface(IDXGIOutput1)`: remember `GetDesc`, then overwrite the vtable
   slot `DuplicateOutput` (index 22) after a `VirtualProtect`.
3. `QueryInterface(IDXGIOutput5)`: overwrite `DuplicateOutput1` (index 26).

Because the vtable is shared, this patches every output, including ones the app
already created. The ClickShare app calls `DuplicateOutput1` and re-creates the
duplication each time a share starts.
The module pins itself (`GET_MODULE_HANDLE_EX_FLAG_PIN`) because the patched
vtable points into it.

### Imports Wine does not have

The app delay-loads most of its imports. When Wine's DLL lacks a function,
the MSVC delay-load helper raises `0xC06D007F` (procedure not found). Nothing
handles it, and the app dies.

App 4.52.0 imports `InitializeTouchInjection` and `InjectTouchInput` from
`user32.dll` this way. It calls the first about two seconds after it connects
to a room. Before it patches the vtable, the worker thread walks the app's
delay-import table. For each of the two functions that the loaded DLL does not
export, it points the import slot at a stub that fails with
`ERROR_CALL_NOT_IMPLEMENTED`. The helper then never runs for that slot. The
log shows each one:

```
csdup: user32.dll has no InjectTouchInput, stubbed
```

### `IDXGIOutputDuplication` implementation

| Method | Behaviour |
|---|---|
| `GetDesc` | shm source: stream size from the shared-memory header. GDI source: output size from `IDXGIOutput::GetDesc().DesktopCoordinates`. `DXGI_FORMAT_B8G8R8A8_UNORM`, 60 Hz, `DesktopImageInSystemMemory = FALSE` |
| `AcquireNextFrame` | shm source: waits for a new `seq` until the caller's timeout expires, no throttle. GDI source: throttles to ~30 fps (returns `DXGI_ERROR_WAIT_TIMEOUT` if the caller's timeout is shorter than the remaining interval) and grabs a frame. Both return the texture as `IDXGIResource` |
| `GetFrameDirtyRects` | one rectangle covering the whole output (`DXGI_ERROR_MORE_DATA` if the buffer is too small) |
| `GetFrameMoveRects` | none |
| `GetFramePointerShape` | none: the cursor is part of the image (drawn by the shim for GDI, embedded by the portal), and `PointerPosition.Visible = FALSE` |
| `MapDesktopSurface` | `DXGI_ERROR_UNSUPPORTED` (the image is in video memory) |
| `ReleaseFrame` | no-op |
| `GetParent` | forwards to the output |

### Frame source

`create_dup` runs each time the app calls `DuplicateOutput*`, that is, each
time a share starts. It chooses the frame source once for the lifetime of the
duplication:

- **shm source** when the shared-memory file written by the capture helper
  ([§9](#9-wayland-portal-capture-helper-and-shared-memory)) opens and its
  header validates.
- **GDI source** otherwise. This is the only source on X11, where
  `clickshare.sh` starts no helper.

The log shows the choice:

```
csdup: shm source 1920x1080 stride 7680 gen 1
csdup: no shm source (err 2), using GDI
```

`err` is the Win32 error code. `2` (`ERROR_FILE_NOT_FOUND`) means the helper
is not running. `13` (`ERROR_INVALID_DATA`) means the file exists but its
header failed validation (wrong magic, width or height of 0 or above 8192,
stride smaller than `width * 4`, or a file shorter than header plus two
frames). A helper that starts after the share began is used from the next
share.

shm source:

1. Map the file read-only (`CreateFileW` on `Z:` + `$CSDUP_CAPTURE`, default
   `Z:\dev\shm\clickshare-capture`, then `CreateFileMappingW`,
   `MapViewOfFile`).
2. Create the texture (below) with the stream size, which can differ from the
   Wine output size.
3. On `AcquireNextFrame`, wait for a new `seq` and call `UpdateSubresource`
   directly from the mapped slot, with the row pitch set to the stride.
4. Apply the reader rules from [§9](#9-wayland-portal-capture-helper-and-shared-memory)
   (generation change, torn read).

GDI source:

1. `BitBlt(SRCCOPY | CAPTUREBLT)` from `GetDC(NULL)` into a top-down 32-bpp DIB
   section. In Wine/X11 the screen DC is the real X root window, so this
   captures the Linux desktop including non-Wine windows.
2. Draw the current cursor with `GetCursorInfo` + `DrawIconEx`.
3. Set alpha to `0xFF`, because GDI leaves it at 0.
4. `ID3D11DeviceContext::UpdateSubresource` into a `D3D11_USAGE_DEFAULT`
   `B8G8R8A8` texture created on the **caller's** D3D11 device (the `IUnknown`
   passed to `DuplicateOutput*`). The app then copies it into its encoder
   pipeline as it would on Windows.

Log output goes to `OutputDebugString` and `C:\csdup.log`. While
`C:\csdup.trace` exists (`CLICKSHARE_TRACE=1` creates it), the shim also logs
every 5 seconds how many frames the app acquired:

```
csdup: 30.0 fps acquired, 0 timeouts (timeout 1000 ms) over 5.0s
```

## 7. Injection (`draal.exe`)

Wine does not implement `AppInit_DLLs`, and proxying one of the app's imported
DLLs would require forwarding every export. `clickshare.sh` uses
[draal](https://github.com/aeoncl/draal) instead. draal adds `csdup.dll` to the
app's import table before the app runs, so the Windows loader loads the shim
together with the app's other DLLs:

1. draal reads `draal.ini` from its own directory.
2. It starts `<its directory>\clickshare_native.exe` with
   `DEBUG_ONLY_THIS_PROCESS`, with its own directory as the working directory.
   The app writes `DLCap.log`/`DXCap.log` into the current directory.
3. It waits for `CREATE_PROCESS_DEBUG_EVENT`, which carries the image base of
   the new process. At that point the loader has not resolved any import yet.
4. It adds `csdup.dll` to the import table in the process memory with
   `DetourUpdateProcessWithDll` from Microsoft Detours.
5. It continues the debug event, detaches with `DebugActiveProcessStop` and
   exits about two seconds after it started. It does not wait for the app.

draal starts the app from its own directory, and the loader looks for
`csdup.dll` in the app's directory. So `draal.exe`, `draal.ini` and
`csdup.dll` all live in
`<prefix>/drive_c/users/<you>/AppData/Local/ClickShare/app-<version>/`, next
to `clickshare_native.exe`. `clickshare.sh` copies them there from `shim/` and
`build/` at every start, only when the bytes differ, through a temporary file
and a rename. [`shim/draal.ini`](../shim/draal.ini) is:

```
[draal]
target_executable = "clickshare_native.exe"
dll_to_inject = "csdup.dll"

[logs]
enabled = true
```

Detours requires the added DLL to export ordinal 1. `csdup.dll` exports only
`DllMain`, which gets ordinal 1 as the only export. To check:

```sh
i686-w64-mingw32-objdump -p build/csdup.dll | grep -A5 'Ordinal/Name'
```

draal writes its log to `%APPDATA%\Draal\draal-clickshare_native.exe.log`,
that is
`<prefix>/drive_c/users/<you>/AppData/Roaming/Draal/draal-clickshare_native.exe.log`.
It records the image base and any failure of the steps above.

`scripts/build.sh` downloads `draal-win32.exe` of draal release 1.1.0 (MIT,
statically links Detours, also MIT) to `build/draal.exe`. It accepts the file
only with the SHA-256
`48a996401fdd5755749738779a29dedfc5f21f2a1d02ef0c27e126cfb3bd43e5`, and it
downloads again when the file in `build/` does not match. The app
is 32-bit, so it needs the 32-bit build. draal works under Wine only in its
default `debugger` mode.

## 8. Audio

The Button's audio function is a plain UAC1 stereo playback device. Observed
behaviour:

- Playing audio to it without an active share produces **no sound** in the
  room.
- With a share running (started by the app under Wine), audio played to the
  sink is heard in the room. Whether the app additionally captures audio
  itself (WASAPI loopback) was not investigated; routing to the sink was enough.
- The PipeWire sink name contains a port suffix that changes on re-plug, for
  example `…-05.analog-stereo` → `…-05.3.analog-stereo`. Default-sink selection
  may fall back to internal speakers. The launcher therefore looks the sink up
  by the substring `Barco_ClickShare` every time.
- The launcher routes audio once, at start. The sink appears a moment after
  the Button's USB device. So while a device with `idVendor` `0600` is under
  `/sys/bus/usb/devices` and no sink matches, the launcher looks again once a
  second, up to 10 times. If no sink matches then, it prints
  `ClickShare Button audio device not found; audio output unchanged.`
  With no such USB device it does not wait. A Button plugged in after the
  start is not picked up.

## 9. Wayland: portal capture helper and shared memory

Under Wayland, Wine's GDI capture only sees X11/XWayland windows. Native
Wayland windows stay black. The compositor gives screen content only through
the XDG desktop portal. A Windows program inside Wine cannot talk to the
portal, so a small Linux program does it and hands the frames to the shim.

### The helper (`capture-helper`)

Source: [`helper/capture-helper.c`](../helper/capture-helper.c), one C11 file.
It uses libdbus-1 for the portal and libpipewire-0.3 for the frames.
[`scripts/build.sh`](../scripts/build.sh) compiles it with the host `cc` into
`build/capture-helper`:

```sh
cc -std=c11 -O2 -Wall -Wextra -o build/capture-helper helper/capture-helper.c \
    $(pkg-config --cflags --libs dbus-1 libpipewire-0.3)
```

On Debian/Ubuntu it needs these packages:

| Package | Needed for |
|---|---|
| `libdbus-1-dev` | build: libdbus-1 headers |
| `libpipewire-0.3-dev` | build: libpipewire-0.3 and SPA headers |
| `libdbus-1-3` | run: libdbus-1 |
| `libpipewire-0.3-0` | run: libpipewire-0.3 |

The build also needs a C compiler and `pkg-config`. If one of these is
missing, `build.sh` prints a note, skips the helper and still builds the
shim. The session also needs `xdg-desktop-portal` with a ScreenCast backend
and PipeWire. GNOME and KDE install both by default.

The helper runs one PipeWire main loop in one thread. The D-Bus socket and
the signals `SIGINT` and `SIGTERM` are sources of that loop.

1. Read the portal properties `version` and `AvailableCursorModes`.
2. `org.freedesktop.portal.ScreenCast.CreateSession`.
3. `SelectSources`: one monitor (`types = 1`, `multiple = false`), cursor mode
   *embedded* if the portal offers it, else *hidden*. With portal version 4 or
   newer, also `persist_mode = 2` (until revoked) and the stored restore token
   if there is one.
4. `Start`. The first time, the system shows a *share your screen* dialog. If
   the reply contains a `restore_token`, the helper saves it to
   `${XDG_CONFIG_HOME:-~/.config}/clickshare-linux/restore-token` (mode 0600).
   Later starts pass the token and skip the dialog, until the user revokes the
   permission in the system settings.
5. `OpenPipeWireRemote` returns a PipeWire file descriptor. The helper
   connects to it with `pw_context_connect_fd` and links a `pw_stream` to the
   node of the first stream in the `Start` reply. It offers the formats BGRA
   and BGRx and asks for memory buffers (MemFd or MemPtr), not DMA-BUF.
6. Copy each frame into the shared-memory file with a stride of width × 4.
   If several buffers are waiting, only the newest is copied. A BGRx frame
   gets its fourth byte set to `0xFF` during the copy. Frames larger than
   8192×8192 are refused.

The output file is `/dev/shm/clickshare-capture`. `--shm PATH` or the
environment variable `CSDUP_CAPTURE` changes it. The helper creates the file
under a temporary name (`<path>.new-<pid>`), writes the header and renames it
into place. On exit it removes the file only if the inode at the path is
still its own. A helper of an earlier session that is still shutting down
therefore never truncates or removes the file of the next one. If the
directory of the file is not writable, the helper exits with code 3 before
it asks the portal. `--trace`
logs the delivered frame rate every 300 frames. Mutter sends a frame only
when the screen changes, so a low rate on a still screen is normal.

| Exit code | Meaning |
|---|---|
| 0 | clean stop (`SIGINT` or `SIGTERM`) |
| 1 | dialog cancelled, or the portal is unavailable |
| 2 | session closed by the system, or the stream ended |
| 3 | stream error, or the shared-memory file cannot be written |

If the helper stops during a share, the shim receives no new frames and
`AcquireNextFrame` returns `DXGI_ERROR_WAIT_TIMEOUT`.

The fork this helper comes from measured it on GNOME 46 (mutter 46.2) with a
1920×1080 monitor at 60 Hz. The portal delivered 38 to 44 fps, limited by
mutter's frame throttle. Mutter sends BGRx. The CPU cost of the C helper
per frame is not measured yet. The app acquires at most 30 fps.

### Shared-memory contract, version 1

This file is the interface between the helper (writer) and the shim (reader).

| Field | Value |
|---|---|
| File | `/dev/shm/clickshare-capture`, or `$CSDUP_CAPTURE`. The shim opens `Z:` followed by the same path. |
| Byte order | little-endian |
| Header size | 4096 bytes |
| Offset 0, `char[8]` | magic `CSDUP001` |
| Offset 8, `u32` | width in pixels |
| Offset 12, `u32` | height in pixels |
| Offset 16, `u32` | stride in bytes per row (≥ width × 4) |
| Offset 20, `u32` | generation. Starts at 1, +1 on any size change. |
| Offset 24, `u32` | seq. 0 = no frame yet, +1 per complete frame. |
| Offset 28, `u32` | reserved |
| Offset 32, `u64` | timestamp of the last frame in nanoseconds (monotonic clock) |
| Frame slots | two, at `4096 + i * stride * height` for i = 0, 1. Frame `seq = k` is in slot `k % 2`. |
| Pixel format | B8G8R8A8, top-down, alpha `0xFF` |
| Size limit | width and height at most 8192 |
| File size | at least `4096 + 2 * stride * height`. The file grows and never shrinks. |

Writer rules:

1. Write the pixels into slot `(seq + 1) % 2`.
2. Write the timestamp.
3. Write the new `seq`.
4. On a size change, write the new width, height and stride, grow the file if
   needed, then increment the generation.

Reader rules (the shim):

1. A new frame is available when `seq` is not 0 and differs from the last `seq`
   it read.
2. Upload the slot of that `seq`, then read the header again.
3. If the generation changed, return `DXGI_ERROR_ACCESS_LOST`. The app then
   releases the duplication and creates a new one, as it does after a display
   mode change on Windows. The new duplication maps the file with the new size.
4. If `seq` advanced by 2 or more during the upload, the writer may have
   overwritten the slot. Upload the newest frame again, once.

Two slots let the writer fill one while the reader copies the other. The
second-read check catches the case where the reader is slower than two frames.

## 10. The launcher (`clickshare.sh`)

`clickshare.sh` reads three environment variables. `CLICKSHARE_PREFIX` sets
the Wine prefix, `CLICKSHARE_NO_AUDIO=1` leaves the audio output unchanged,
and `CLICKSHARE_TRACE=1` turns on frame-rate logging in the shim and the
capture helper. `wine` and `wineserver` come from `PATH`.

Start:

1. Check that the app and the built shim exist.
2. Copy draal and the shim into the newest `app-*` directory
   ([§7](#7-injection-draalexe)).
3. Route audio to the Button ([§8](#8-audio)).
4. Create `C:\csdup.trace` if `CLICKSHARE_TRACE=1`, else remove it.
5. `wineserver -k`, to stop what an earlier start left running in the prefix.

On X11 the script then runs `exec wine draal.exe` in the app directory. It
ends when draal exits, about two seconds after draal started the app. The app
keeps running.

On a Wayland session (`WAYLAND_DISPLAY` set or `XDG_SESSION_TYPE=wayland`)
the helper must run as long as the app, so the script stays in the
foreground:

1. Start the capture helper in the background
   ([§9](#9-wayland-portal-capture-helper-and-shared-memory)).
2. Run `wine draal.exe` in the app directory.
3. Wait for the helper. A background `wineserver -w` returns when every
   process of the prefix has exited and then sends `SIGTERM` to the helper.
4. If the helper exited with code 2, run `wineserver -k`. Code 2 means the
   portal session was closed, for example with the GNOME sharing indicator.
   The helper does not open a second session, so later shares would get no
   picture. The app is closed instead of left running without a source.
5. Exit with draal's status.

`SIGINT` or `SIGTERM` to the script runs `wineserver -k`, which also ends the
helper through step 3. Without `build/capture-helper` the script prints a
note and goes on as on X11. A helper that exits with another code, for
example 1 because the user cancelled the portal dialog, does not stop the
app. The shim then uses GDI.

## 11. Debugging reference

```sh
export WINEPREFIX=~/.wine-clickshare

# HID enumeration and traffic (very verbose)
WINEDEBUG=+hid sh clickshare.sh 2>hid.log

# raw USB enumeration (wineusb / libusb)
WINEDEBUG=+wineusb wine cmd /c exit 2>&1 | grep 0600

# which DLLs the app loads
WINEDEBUG=+loaddll sh clickshare.sh 2>&1 | grep Loaded

# device tree as Wine sees it
wine reg query 'HKLM\System\CurrentControlSet\Enum\USB' | grep 0600
wine reg query 'HKLM\System\CurrentControlSet\Enum\HID' | grep 0600

# app log (most useful)
tail -f "$WINEPREFIX/drive_c/users/$USER/AppData/Local/Barco/ClickShare App/clickshare.log"
# shim log
cat "$WINEPREFIX/drive_c/csdup.log"
# draal log
cat "$WINEPREFIX"/drive_c/users/*/AppData/Roaming/Draal/draal-clickshare_native.exe.log

# capture helper alone; stop with Ctrl+C, then check the exit code
build/capture-helper --trace; echo $?
# while the helper runs: check the header, count frames, save one as PNG
python3 scripts/read-capture.py /tmp/frame.png
# the launcher against stubbed wine, wineserver, pactl and helper
sh scripts/test-launcher.sh
# the shared-memory file while the helper runs
od -A d -t x1 -N 40 /dev/shm/clickshare-capture
```

Typical healthy shim log:

```
csdup: patched DuplicateOutput
csdup: patched DuplicateOutput1
csdup: DuplicateOutput1 called
csdup: shm source 1920x1080 stride 7680 gen 1
csdup: duplication created 1920x1080 at 0,0
```

On X11 the `shm source` line reads `no shm source (err 2), using GDI`.

## 12. Ideas for future work

- **Upstream:** implement `IDXGIOutput1::DuplicateOutput` in Wine itself
  (wined3d could read back the X11 root window, or use XDamage for dirty rects).
  That would make the shim unnecessary for this and other screen-sharing apps.
- **Performance:** dirty rectangles via XDamage, MIT-SHM capture, or GPU upload
  without the intermediate DIB.
- **Window sharing:** hook the `PrintWindow`-based path.
- **Packaging:** a Lutris/Bottles installer script or a Flatpak.
