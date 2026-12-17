#!/bin/sh
# Starts the ClickShare app under Wine with the DXGI Desktop Duplication shim
# loaded, and routes system audio to the ClickShare Button.
#
# Usage: sh clickshare.sh
#
# Environment:
#   CLICKSHARE_PREFIX   Wine prefix to use (default: ~/.wine-clickshare)
#   CLICKSHARE_NO_AUDIO set to 1 to leave the audio output unchanged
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
    SINK=$(pactl list short sinks | awk '/Barco_ClickShare/ {print $2; exit}')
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

wineserver -k 2>/dev/null
cd "$APPDIR" || exit 1
exec wine "$APPDIR/draal.exe"
