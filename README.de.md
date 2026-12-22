# ClickShare unter Linux

Teile deinen **Linux-Desktop inklusive Ton** mit einem **ClickShare Button**
(USB-Dongle) auf ein Barco-ClickShare-Raumsystem. Barco bietet die
ClickShare-App nur für Windows und macOS an. Dieses Projekt bringt die
Windows-App unter Wine zum Laufen.

> 🇬🇧 English version: [README.md](README.md). Die technischen Details stehen
> (auf Englisch) in [docs/TECHNICAL.md](docs/TECHNICAL.md).

| | Status |
|---|---|
| Button wird erkannt, Kopplung mit dem Raum | ✅ |
| Desktop-Bild auf dem Raumbildschirm | ✅ (über den mitgelieferten Shim) |
| Ton im Raum | ✅ |
| Einzelnes Fenster teilen | ❓ ungetestet (Vorschau bleibt schwarz) |
| Wayland (Bildschirmaufnahme über das Desktop-Portal) | ✅ Desktop-Bild, siehe unten |
| Getestet mit | Pop!_OS 22.04, GNOME unter **X11**, Wine 11.0 (WineHQ), ClickShare-App 4.36.0, Button USB-ID `0600:00ce` |
| | Ubuntu 24.04, GNOME 46 unter **Wayland**, Wine 11.0 (soda-Runner im Bottles-Flatpak), ClickShare-App 4.52.0, Button USB-ID `0600:00ce` |

Die Wayland-Aufnahme stammt aus einem Fork dieses
Projekts. Der Fork hat sie unter Ubuntu 24.04 mit GNOME 46 unter Wayland und
App 4.52.0 getestet, mit einem Aufnahmeprogramm in Rust und Wine in Bottles.
Dieses Repository enthält eine Portierung nach C und POSIX-sh. Die
Portierung hat im Wayland-Aufbau der Tabelle den Desktop auf dem
Raumbildschirm gezeigt. Ton im Raum, ein zweiter Monitor und gebrochene
Skalierung sind unter Wayland nicht getestet. Rückmeldungen sind
willkommen.

> **Hinweis:** Dies ist ein inoffizielles Community-Projekt. Es steht in keiner
> Verbindung zu Barco und wird von Barco weder unterstützt noch empfohlen.
> „ClickShare“ und „Barco“ sind Marken der Barco N.V. Das Repository enthält
> **keine Barco-Software**; du brauchst einen eigenen ClickShare-Installer.

---

## Funktionsweise

```
 Linux-Desktop (X11: GDI BitBlt in Wine; Wayland: Portal → capture-helper → /dev/shm)
        │
        ▼
 ┌───────────────────┐   DuplicateOutput()   ┌────────────────────────────┐
 │ csdup.dll (Shim)  │◀─────────────────────│ clickshare_native.exe      │
 │ IDXGIOutput-      │──── D3D11-Textur ───▶│ (ClickShare-App, Wine 11)  │
 │ Duplication       │                       └──────────────┬─────────────┘
 └───────────────────┘                     HID (hidraw)     │ Videostrom
                                                            ▼
 PipeWire/PulseAudio ── USB-Audio ──────────────▶ ClickShare Button ── WLAN ──▶ Basis ──▶ Raumbildschirm
```

1. **Die ClickShare-App** (`clickshare_native.exe`) ist ein natives
   Qt/C++-Programm. Sie wird direkt aus Barcos `ClickShare_Setup.exe`
   ausgepackt. Das umgeht den Squirrel-Installer, der das volle .NET Framework
   braucht und unter Wine nicht funktioniert.
2. **Wine 11** gibt der App über `hidraw` Zugriff auf die HID-Schnittstellen des
   Buttons. Eine udev-Regel vergibt die nötigen Rechte.
3. **Bildschirmaufnahme:** Die App nimmt den Desktop ausschließlich über
   *DXGI Desktop Duplication* auf (`IDXGIOutput1::DuplicateOutput`). Wine hat
   diese Funktion nicht implementiert, deshalb bleibt der Raumbildschirm schwarz.
   Die kleine Shim-DLL `csdup.dll` rüstet sie nach und lädt jedes Bild in eine
   D3D11-Textur für die App. Die Bilder kommen aus einer von zwei Quellen:
   - **Wayland:** `build/capture-helper`, ein kleines C-Programm, holt den
     Bildschirm über das Desktop-Portal und schreibt jedes Bild in die
     Shared-Memory-Datei
     `/dev/shm/clickshare-capture`. Der Shim liest diese Datei.
   - **X11, oder ohne laufendes Aufnahmeprogramm:** Der Shim liest den
     Bildschirm per GDI `BitBlt` aus (das funktioniert unter Wine) und
     zeichnet den Mauszeiger ein.

   [draal](https://github.com/aeoncl/draal) startet die App und trägt den Shim
   in ihre Importtabelle ein. So wird der Shim zusammen mit der App geladen.
4. **Ton:** Der Button ist zugleich eine USB-Soundkarte. Während einer Freigabe
   gibt er alles, was an ihn ausgegeben wird, im Raum wieder. Der Launcher macht
   ihn zur Standard-Audioausgabe.

---

## Voraussetzungen

- Ein **ClickShare Button**, der sich mit einer ClickShare-Basis verbindet.
  Getestet mit einem Button mit der USB-ID `0600:00ce` und Raumkamera
  `0600:0114`.
- `ClickShare_Setup.exe`, der Windows-Installer der ClickShare-App (siehe
  [Schritt 3](#3-clickshare_setupexe-besorgen)).
- Linux mit **X11-Sitzung**, oder eine **Wayland-Sitzung** mit
  `xdg-desktop-portal`, einem ScreenCast-Backend (GNOME:
  `xdg-desktop-portal-gnome`, KDE: `xdg-desktop-portal-kde`) und PipeWire.
  Unter Wayland wird das Aufnahmeprogramm aus C-Quelltext gebaut. Installiere
  vor dem Setup die Pakete für den Bau (Debian/Ubuntu):
  `build-essential pkg-config libdbus-1-dev libpipewire-0.3-dev`. Zur Laufzeit
  braucht es `libdbus-1-3` und `libpipewire-0.3-0`. Ein Desktop mit PipeWire
  hat beide schon.
- **Wine ≥ 9** (getestet: 11.0). Das Wine 6.0 aus Ubuntu 22.04 ist **zu alt**:
  Die App stürzt beim Start ab.
- `python3` (für das Setup), `curl`, `pactl` (PipeWire oder PulseAudio), optional `7z` (`p7zip-full`).
- Einmalig Root-Rechte für die udev-Regel und gegebenenfalls für Wine.

---

## Installation

### 1. Wine

Version prüfen:

```sh
wine --version
```

Ist sie älter als 9, installierst du das aktuelle WineHQ-Wine. Auf Ubuntu und
Ablegern wie Pop!_OS oder Mint:

```sh
sudo sh scripts/install-winehq.sh
```

### 2. USB-Rechte (udev)

```sh
sudo sh scripts/install-udev-rule.sh
```

Die Regel [`udev/70-clickshare.rules`](udev/70-clickshare.rules) gibt dem am
Rechner angemeldeten Benutzer Zugriff auf alle Barco-Geräte (Hersteller-ID
`0600`). **Den Button danach abziehen und wieder einstecken.**

### 3. `ClickShare_Setup.exe` besorgen

Du brauchst den Windows-Installer der ClickShare-App (getestet: 4.36.0):

- *ClickShare App für Windows* von Barcos Website herunterladen (barco.com →
  ClickShare → Apps/Downloads).
- Oder den Button einstecken und den Launcher darauf unter Wine starten:
  `wine /media/$USER/ClickShare/ClickShare_for_Windows.exe`. EULA annehmen und
  auf *Installieren* klicken. Der Launcher lädt `ClickShare_Setup.exe` nach
  `~/Downloads`. Die anschließende .NET-Installation **abbrechen** bzw. mit
  `wineserver -k` beenden: Sie hängt unter Wine und wird nicht gebraucht.

### 4. Einrichten

```sh
sh scripts/setup.sh ~/Downloads/ClickShare_Setup.exe
```

Das Skript erledigt drei Dinge:

1. Es legt einen eigenen Wine-Prefix in `~/.wine-clickshare` an. Den Ort kannst
   du mit `CLICKSHARE_PREFIX=...` ändern.
2. Es packt die App in den Prefix aus.
3. Es baut `build/csdup.dll`. Ohne installiertes
   MinGW-w64 lädt es dafür eine feste Zig-Version nach `.toolchain/`, ohne
   Root-Rechte. Außerdem lädt es eine feste Version von `draal.exe` nach
   `build/` und prüft ihre SHA-256-Summe. Danach baut es das
   Wayland-Aufnahmeprogramm `build/capture-helper` aus
   `helper/capture-helper.c`. Fehlen die Pakete für den Bau, gibt es einen
   Hinweis aus und überspringt das Programm. Führe nach der Installation der
   Pakete `sh scripts/build.sh` noch einmal aus.

---

## Benutzung

1. ClickShare Button einstecken.
2. Starten:
   ```sh
   sh clickshare.sh
   ```
   Der Launcher macht Folgendes:
   - Er kopiert `build/draal.exe`, `shim/draal.ini` und `build/csdup.dll` in
     das App-Verzeichnis neben `clickshare_native.exe`, wenn sie sich
     geändert haben. Ein neu gebauter Shim wird beim nächsten Start benutzt,
     ohne dass du das Setup wiederholst.
   - Er stellt den Button als Standard-Audioausgabe ein. Das macht er nur
     einmal beim Start, also den Button vorher einstecken. Wurde der Button
     gerade erst eingesteckt, wartet der Launcher bis zu 10 Sekunden auf
     dessen Audiogerät. Das kannst du mit `CLICKSHARE_NO_AUDIO=1` abschalten.
   - Unter Wayland startet er das Aufnahmeprogramm. Beim ersten Mal fragt das
     System, welcher Bildschirm geteilt werden soll. Das Programm merkt sich
     die Auswahl in `~/.config/clickshare-linux/restore-token`.
   - Er startet die App über draal im Wine-Prefix.
3. Die App zeigt *Für den Raum freigeben*. Den Button drücken oder auf
   **Desktop 1** klicken.
4. Unter X11 kehrt der Launcher etwa zwei Sekunden nach dem Start der App
   zurück. Die App läuft weiter. Unter Wayland bleibt der Launcher im
   Terminal, solange die App läuft, weil das Aufnahmeprogramm so lange laufen
   muss wie die App. Endet die App, beendet der Launcher das
   Aufnahmeprogramm. Strg+C im Terminal beendet die App und das
   Aufnahmeprogramm. Wenn du die Bildschirmfreigabe auf dem Desktop beendest,
   zum Beispiel über die GNOME-Freigabeanzeige, schließt der Launcher die
   App, weil spätere Freigaben kein Bild mehr bekämen. Starte `clickshare.sh`
   erneut, um wieder zu teilen.

Umgebungsvariablen von `clickshare.sh`:

| Variable | Bedeutung |
|---|---|
| `CLICKSHARE_PREFIX` | Wine-Prefix (Standard `~/.wine-clickshare`). Auch `setup.sh` liest sie. |
| `CLICKSHARE_NO_AUDIO` | `1` lässt die Audioausgabe unverändert. |
| `CLICKSHARE_TRACE` | `1` protokolliert Bildraten: der Shim alle 5 Sekunden in `csdup.log`, das Aufnahmeprogramm auf stderr. |
| `CSDUP_CAPTURE` | Pfad der Shared-Memory-Datei (Standard `/dev/shm/clickshare-capture`). |

Danach die Audioausgabe wieder auf die eigenen Lautsprecher stellen, zum
Beispiel unter *Einstellungen → Ton*.

---

## Fehlerbehebung

| Symptom | Ursache / Lösung |
|---|---|
| App meldet *„Schließen Sie einen ClickShare Button an“* | Kein HID-Zugriff. udev-Regel prüfen (Schritt 2), Button neu einstecken, `wineserver -k`. |
| Raum zeigt den ClickShare-Rahmen, aber **schwarzes Bild** | Der Shim ist nicht geladen. Prüfe `$WINEPREFIX/drive_c/csdup.log`: Dort muss `patched DuplicateOutput` und `duplication created` stehen. App nur über `clickshare.sh` starten. Fehlt die Zeile `patched`, lies das draal-Log (unten). |
| Bild unter **Wayland** schwarz oder nur Wine-Fenster sichtbar | Der Shim ist auf GDI zurückgefallen. `csdup.log` zeigt `no shm source (err N), using GDI` statt `shm source BxH ...`. `err 2`: Das Aufnahmeprogramm läuft nicht. Seine Meldungen (`capture-helper: ...`) stehen im Terminal: Dialog abgebrochen oder Portal fehlt. Meldet der Launcher `capture helper not built`, installiere die Pakete für den Bau und führe `sh scripts/build.sh` aus. `err 13`: Die Datei existiert, aber ihr Kopf ist ungültig. |
| Der Dialog *Bildschirm freigeben* erscheint bei jedem Start | Das Portal ist älter als Version 4 und kann sich die Auswahl nicht merken. |
| **Kein Ton** im Raum | Die Standardausgabe ist nicht der Button. Prüfe mit `pactl get-default-sink`. Der Sink-Name ändert sich nach dem Neueinstecken. Ton kommt nur während einer Freigabe an. |
| Absturz beim Start (`RoGetActivationFactory`, `c0000005`) | Wine zu alt. Wine ≥ 9 installieren. |
| Dialog *„.NET Framework Initialization Error“* | Harmlos, mit OK schließen. |
| .NET-Installer hängt bei *„netfx_Full_LDR.mzz“* | `ClickShare_Setup.exe` wurde direkt ausgeführt. Mit `wineserver -k` beenden und stattdessen `scripts/setup.sh` nutzen. |

**Logs:**

- App: `$WINEPREFIX/drive_c/users/$USER/AppData/Local/Barco/ClickShare App/clickshare.log`
- Shim: `$WINEPREFIX/drive_c/csdup.log`
- draal: `$WINEPREFIX/drive_c/users/$USER/AppData/Roaming/Draal/draal-clickshare_native.exe.log`
- Aufnahmeprogramm: das Terminal, in dem `clickshare.sh` läuft

---

## Einschränkungen

- **Wayland ist mit dem Aufnahmeprogramm dieses Repositorys noch nicht
  getestet** (siehe Statustabelle). Ohne das Programm sieht Wines
  GDI-Aufnahme nur X11- bzw. XWayland-Fenster.
- Unter Wayland nimmt das Programm einen Bildschirm auf, den du im
  Portal-Dialog auswählst.
- **Einzelne Fenster teilen** ist ungetestet; die Vorschau in der App bleibt
  schwarz. Nutze die Desktop-Freigabe.
- **Etwa 30 fps über CPU-Kopien** (per GDI oder unter Wayland aus dem Shared
  Memory). Das reicht gut für Folien und Dokumente,
  ist aber nicht ideal für Videos.
- Funktionen, die .NET brauchen (Kalender/Outlook), und Auto-Update fehlen.

---

## Deinstallation

```sh
rm -rf ~/.wine-clickshare
rm -rf ~/.config/clickshare-linux
sudo rm /etc/udev/rules.d/70-clickshare.rules && sudo udevadm control --reload
rm -rf build .toolchain
```

## Lizenz

Der Code in diesem Repository steht unter der [MIT-Lizenz](LICENSE). Die
ClickShare-Software ist proprietäre Software der Barco N.V. und fällt **nicht**
unter diese Lizenz. Für ihre Nutzung gilt Barcos EULA.

Der Build lädt `draal-win32.exe` aus
[draal](https://github.com/aeoncl/draal) Version 1.1.0, MIT-Lizenz. Sie
enthält statisch gelinkt [Microsoft Detours](https://github.com/microsoft/Detours),
ebenfalls MIT-Lizenz. Das Repository enthält sie nicht.
