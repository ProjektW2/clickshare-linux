#!/bin/sh
# Builds the DXGI Desktop Duplication shim (csdup.dll) as a 32-bit Windows DLL
# and downloads a pinned draal.exe, which starts the app with the shim, into
# build/. Also builds the Wayland capture helper (build/capture-helper) as a
# native program.
#
# The shim uses i686-w64-mingw32-gcc if installed, otherwise a pinned Zig
# toolchain downloaded into .toolchain/ (no root needed). The helper uses the
# host cc with libdbus-1 and libpipewire-0.3. Without them the helper is
# skipped, which only matters on a Wayland session.
#
# Usage: sh scripts/build.sh
set -e

DIR=$(cd "$(dirname "$0")/.." && pwd)
OUT="$DIR/build"
SRC="$DIR/shim"
ZIG_VERSION=0.14.1
# From https://ziglang.org/download/index.json
ZIG_SHA256=24aeeec8af16c381934a6cd7d95c807a8cb2cf7df9fa40d359aa884195c4716c
DRAAL_VERSION=1.1.0
# draal-win32.exe from https://github.com/aeoncl/draal/releases
DRAAL_SHA256=48a996401fdd5755749738779a29dedfc5f21f2a1d02ef0c27e126cfb3bd43e5
mkdir -p "$OUT"

if command -v i686-w64-mingw32-gcc >/dev/null 2>&1; then
    echo "Building with MinGW-w64"
    i686-w64-mingw32-gcc -O2 -shared -o "$OUT/csdup.dll" "$SRC/csdup.c" \
        -ld3d11 -ldxgi -lgdi32 -luser32 -static-libgcc
else
    ZIG="$DIR/.toolchain/zig-x86_64-linux-$ZIG_VERSION/zig"
    if [ ! -x "$ZIG" ]; then
        if command -v zig >/dev/null 2>&1; then
            ZIG=$(command -v zig)
        else
            echo "Downloading Zig $ZIG_VERSION into .toolchain/"
            mkdir -p "$DIR/.toolchain"
            curl -fL -o "$DIR/.toolchain/zig.tar.xz" \
                "https://ziglang.org/download/$ZIG_VERSION/zig-x86_64-linux-$ZIG_VERSION.tar.xz"
            if ! echo "$ZIG_SHA256  $DIR/.toolchain/zig.tar.xz" | sha256sum -c --status; then
                rm -f "$DIR/.toolchain/zig.tar.xz"
                echo "Zig download failed the SHA-256 check." >&2
                exit 1
            fi
            tar -C "$DIR/.toolchain" -xf "$DIR/.toolchain/zig.tar.xz"
            rm "$DIR/.toolchain/zig.tar.xz"
        fi
    fi
    echo "Building with $("$ZIG" version | sed 's/^/Zig /')"
    "$ZIG" cc -target x86-windows-gnu -O2 -shared -o "$OUT/csdup.dll" "$SRC/csdup.c" \
        -ld3d11 -ldxgi -lgdi32 -luser32
    rm -f "$OUT"/*.pdb "$OUT"/*.lib
fi

if ! echo "$DRAAL_SHA256  $OUT/draal.exe" | sha256sum -c --status 2>/dev/null; then
    echo "Downloading draal $DRAAL_VERSION into build/"
    curl -fL -o "$OUT/draal.exe.part" \
        "https://github.com/aeoncl/draal/releases/download/$DRAAL_VERSION/draal-win32.exe"
    if ! echo "$DRAAL_SHA256  $OUT/draal.exe.part" | sha256sum -c --status; then
        rm -f "$OUT/draal.exe.part"
        echo "draal download failed the SHA-256 check." >&2
        exit 1
    fi
    mv -f "$OUT/draal.exe.part" "$OUT/draal.exe"
fi

HELPER_LIBS="dbus-1 libpipewire-0.3"
if command -v cc >/dev/null 2>&1 && command -v pkg-config >/dev/null 2>&1 &&
        pkg-config --exists $HELPER_LIBS; then
    echo "Building the Wayland capture helper"
    cc -std=c11 -O2 -Wall -Wextra -o "$OUT/capture-helper" "$DIR/helper/capture-helper.c" \
        $(pkg-config --cflags --libs $HELPER_LIBS)
else
    rm -f "$OUT/capture-helper"
    echo "Wayland capture helper not built. It needs cc, pkg-config and the packages libdbus-1-dev libpipewire-0.3-dev."
fi

ls -l "$OUT/csdup.dll" "$OUT/draal.exe"
[ ! -x "$OUT/capture-helper" ] || ls -l "$OUT/capture-helper"
