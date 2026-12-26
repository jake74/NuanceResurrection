#!/bin/sh
# mac/build.sh <build folder>: the Mac test app, signed for this Mac only.
# Makes <build folder>/NuanceWasm.app. The app holds no page, core or game:
# it is told where they are when it is started (see Main.swift).
set -e
OUT=$(mkdir -p "$1" && cd "$1" && pwd); cd "$(dirname "$0")"
APP="$OUT/NuanceWasm.app"
mkdir -p "$APP/Contents/MacOS"
cp Info.plist "$APP/Contents/Info.plist"
swiftc -O -o "$APP/Contents/MacOS/NuanceWasm" Main.swift -framework Cocoa -framework WebKit -framework Network
codesign --force --sign - "$APP"
echo "$APP"
