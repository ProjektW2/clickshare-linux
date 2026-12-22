#!/bin/sh
# Runs clickshare.sh against stubbed wine, wineserver, pactl and capture helper
# in a temporary prefix, and checks what it starts, waits for and stops.
# Needs no Wine and no Button.
#
# Usage: sh scripts/test-launcher.sh
SCRIPT=$(cd "$(dirname "$0")/.." && pwd)/clickshare.sh
T=$(mktemp -d)
FAILS=0

assert() {
    if eval "$1"; then echo "ok   $2"; else echo "FAIL $2"; FAILS=$((FAILS + 1)); fi
}

mkdir -p "$T/repo/build" "$T/repo/shim" "$T/stubs" "$T/tools"
cp "$SCRIPT" "$T/repo/clickshare.sh"
echo dll >"$T/repo/build/csdup.dll"
echo exe >"$T/repo/build/draal.exe"
echo ini >"$T/repo/shim/draal.ini"
APP="$T/prefix/drive_c/users/u/AppData/Local/ClickShare/app-1.0"
mkdir -p "$APP"
: >"$APP/clickshare_native.exe"

for tool in sh ls sort tail cmp cp mv awk cut dirname touch rm sleep cat grep sed date kill; do
    ln -s "$(command -v $tool)" "$T/tools/$tool"
done

cat >"$T/stubs/wine" <<EOF
#!/bin/sh
echo "wine \$*" >>"$T/log"
touch "$T/app-running"
exit 7
EOF
cat >"$T/stubs/wineserver" <<EOF
#!/bin/sh
echo "wineserver \$*" >>"$T/log"
case \$1 in
-k) rm -f "$T/app-running" ;;
-w) while [ -e "$T/app-running" ]; do sleep 0.1; done ;;
esac
EOF
cat >"$T/stubs/pactl" <<EOF
#!/bin/sh
echo "pactl \$*" >>"$T/log"
[ "\$*" = "list short sinks" ] || exit 0
n=\$(grep -c "^pactl list short sinks" "$T/log")
[ "\$n" -ge 3 ] && printf '7\\talsa_output.usb-Barco_ClickShare_1-05.analog-stereo\\tPipeWire\\n'
exit 0
EOF
cat >"$T/helper.stub" <<EOF
#!/bin/sh
echo "helper \$*" >>"$T/log"
trap 'echo helper-term >>"$T/log"; exit 0' TERM
while :; do
    [ -e "$T/stop-share" ] && exit 2
    [ -e "$T/cancel" ] && exit 1
    sleep 0.1
done
EOF
chmod +x "$T/stubs/"* "$T/helper.stub"

launch() {
    exec env -i HOME="$T" PATH="$T/stubs:$T/tools" CLICKSHARE_PREFIX="$T/prefix" CLICKSHARE_NO_AUDIO=1 "$@" \
        sh "$T/repo/clickshare.sh" >"$T/out" 2>&1
}
reset() { : >"$T/log"; rm -f "$T/app-running" "$T/stop-share" "$T/cancel" "$T/repo/build/capture-helper"; }
with_helper() { cp "$T/helper.stub" "$T/repo/build/capture-helper"; }

reset; with_helper
(launch XDG_SESSION_TYPE=x11)
assert '[ $? = 7 ]' 'x11: exits with draal status'
assert 'grep -q "^wine .*draal.exe" "$T/log"' 'x11: starts draal'
assert '! grep -q "^helper" "$T/log"' 'x11: no capture helper'
assert '[ ! -e "$T/prefix/drive_c/csdup.trace" ]' 'x11: no trace file by default'
assert 'cmp -s "$T/repo/build/csdup.dll" "$APP/csdup.dll"' 'x11: shim installed next to the app'

reset; with_helper
launch WAYLAND_DISPLAY=wayland-0 CLICKSHARE_TRACE=1 &
PID=$!
sleep 1
assert 'kill -0 $PID 2>/dev/null' 'wayland: launcher stays while the app runs'
assert 'grep -q "^helper --trace" "$T/log"' 'wayland: helper started with --trace'
assert '[ -e "$T/prefix/drive_c/csdup.trace" ]' 'wayland: trace file created'
assert '! grep -q helper-term "$T/log"' 'wayland: helper alive while the app runs'
rm -f "$T/app-running"
wait $PID
assert '[ $? = 7 ]' 'wayland: exits with draal status after the app'
assert 'grep -q helper-term "$T/log"' 'wayland: helper stopped after the app'
assert '! grep -q "wineserver -k9\|wineserver -k$" "$T/log" || [ "$(grep -c "wineserver -k" "$T/log")" = 1 ]' 'wayland: only the start-up wineserver -k'

reset; with_helper
launch XDG_SESSION_TYPE=wayland &
PID=$!
sleep 1
kill -TERM $PID
wait $PID
assert '[ ! -e "$T/app-running" ]' 'signal: app stopped through wineserver -k'
assert 'grep -q helper-term "$T/log"' 'signal: helper stopped'
assert '[ ! -e "$T/prefix/drive_c/csdup.trace" ]' 'trace file removed without CLICKSHARE_TRACE'

reset
(launch WAYLAND_DISPLAY=wayland-0)
assert '[ $? = 7 ]' 'no helper: falls back to the plain start'
assert 'grep -q "capture helper not built" "$T/out"' 'no helper: says so'

reset; with_helper
launch XDG_SESSION_TYPE=wayland &
PID=$!
sleep 1
touch "$T/stop-share"
wait $PID
assert '[ $? = 7 ]' 'share stopped: launcher exits with draal status'
assert '[ ! -e "$T/app-running" ]' 'share stopped: app closed through wineserver -k'
assert 'grep -q "Screen share stopped" "$T/out"' 'share stopped: says so'

reset; with_helper; touch "$T/cancel"
launch XDG_SESSION_TYPE=wayland &
PID=$!
sleep 1
assert 'kill -0 $PID 2>/dev/null && [ -e "$T/app-running" ]' 'helper failed: app keeps running'
rm -f "$T/app-running"
wait $PID
assert '[ $? = 7 ]' 'helper failed: launcher exits after the app'

if grep -qsx 0600 /sys/bus/usb/devices/*/idVendor; then
    reset
    (launch XDG_SESSION_TYPE=x11 CLICKSHARE_NO_AUDIO=0)
    assert '[ "$(grep -c "^pactl list short sinks" "$T/log")" = 3 ]' 'audio: waits until the sink appears'
    assert 'grep -q "^pactl set-default-sink alsa_output.usb-Barco_ClickShare" "$T/log"' 'audio: routes to the late sink'
else
    reset
    (launch XDG_SESSION_TYPE=x11 CLICKSHARE_NO_AUDIO=0)
    assert '[ "$(grep -c "^pactl list short sinks" "$T/log")" = 1 ]' 'audio: no wait without a Button on USB'
    assert 'grep -q "audio device not found" "$T/out"' 'audio: says so'
fi

rm -rf "$T"
echo "$FAILS failure(s)"
exit $FAILS
