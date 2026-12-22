#!/bin/sh
# Starts the ClickShare app under Wine with the DXGI Desktop Duplication shim
# loaded, and routes system audio to the ClickShare Button. On a Wayland
# session it also runs the portal capture helper.
#
# Usage: sh clickshare.sh
#
# Environment:
#   CLICKSHARE_PREFIX   Wine prefix to use (default: ~/.wine-clickshare)
#   CLICKSHARE_NO_AUDIO set to 1 to leave the audio output unchanged
#   CLICKSHARE_TRACE    set to 1 to log frame rates (capture helper on stderr,
#                       shim in csdup.log)
DIR=$(cd "$(dirname "$0")" && pwd)
export WINEPREFIX=${CLICKSHARE_PREFIX:-$HOME/.wine-clickshare}
export WINEDLLOVERRIDES="mscoree,mshtml="
export WINEDEBUG=${WINEDEBUG:--all}

APPDIR=$(ls -d "$WINEPREFIX"/drive_c/users/*/AppData/Local/ClickShare/app-*/ 2>/dev/null | sort -V | tail -n 1)
APPDIR=${APPDIR%/}
if [ -z "$APPDIR" ] || [ ! -f "$APPDIR/clickshare_native.exe" ]; then
    echo "ClickShare app not found in $WINEPREFIX. Run scripts/setup.sh first." >&2
    exit 1
fi
if [ ! -f "$DIR/build/csdup.dll" ] || [ ! -f "$DIR/build/draal.exe" ]; then
    echo "Shim not built. Run: sh scripts/build.sh" >&2
    exit 1
fi

# draal starts only the program next to it, and the loader looks for csdup.dll
# next to the app, so all three files go into the app directory.
install_file() {
    cmp -s "$1" "$2" && return
    cp "$1" "$2.new" && mv -f "$2.new" "$2"
}
install_file "$DIR/build/draal.exe" "$APPDIR/draal.exe" &&
install_file "$DIR/shim/draal.ini" "$APPDIR/draal.ini" &&
install_file "$DIR/build/csdup.dll" "$APPDIR/csdup.dll" || exit 1

# The Button is a USB audio device. It forwards audio to the room only while
# a share is running, so it can stay the default output for the whole session.
if [ "${CLICKSHARE_NO_AUDIO:-0}" != 1 ] && command -v pactl >/dev/null 2>&1; then
    # The sink appears a moment after the Button's USB device does.
    TRIES=10
    while SINK=$(pactl list short sinks | awk '/Barco_ClickShare/ {print $2; exit}')
        [ -z "$SINK" ] && [ "$TRIES" -gt 0 ] && grep -qsx 0600 /sys/bus/usb/devices/*/idVendor
    do
        sleep 1
        TRIES=$((TRIES - 1))
    done
    if [ -n "$SINK" ]; then
        pactl set-default-sink "$SINK"
        pactl set-sink-mute "$SINK" 0
        for i in $(pactl list short sink-inputs | cut -f1); do
            pactl move-sink-input "$i" "$SINK" 2>/dev/null
        done
        echo "Audio output -> $SINK"
    else
        echo "ClickShare Button audio device not found; audio output unchanged."
    fi
fi

TRACE=${CLICKSHARE_TRACE:-0}
if [ "$TRACE" = 1 ]; then
    touch "$WINEPREFIX/drive_c/csdup.trace"
else
    rm -f "$WINEPREFIX/drive_c/csdup.trace"
fi

wineserver -k 2>/dev/null
cd "$APPDIR" || exit 1

if [ -z "$WAYLAND_DISPLAY" ] && [ "$XDG_SESSION_TYPE" != wayland ]; then
    exec wine "$APPDIR/draal.exe"
fi
if [ ! -x "$DIR/build/capture-helper" ]; then
    echo "capture helper not built; no Wayland capture, the shim falls back to GDI." >&2
    exec wine "$APPDIR/draal.exe"
fi

if [ "$TRACE" = 1 ]; then
    "$DIR/build/capture-helper" --trace &
else
    "$DIR/build/capture-helper" &
fi
HELPER=$!
trap 'wineserver -k 2>/dev/null' INT TERM
wine "$APPDIR/draal.exe"
STATUS=$?
# draal exits about two seconds after starting the app, but the helper must
# live as long as the app, so the script waits for the whole Wine session.
(wineserver -w; kill "$HELPER" 2>/dev/null) &
# A trapped signal interrupts wait while the helper still runs.
while kill -0 "$HELPER" 2>/dev/null; do
    wait "$HELPER"
    CODE=$?
done
# Exit code 2: the screen share was stopped on the desktop. Later shares would
# get no picture, so the app goes too.
if [ "$CODE" = 2 ]; then
    echo "Screen share stopped; closing the ClickShare app." >&2
    wineserver -k 2>/dev/null
fi
wait
exit "$STATUS"
