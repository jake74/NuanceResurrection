#!/bin/sh
# ios/build.sh <core build folder> <output folder> [device]: the iPhone test app.
# Without 'device', for the simulator. With it, set TEAM. Installs nothing.
# The project is made in the output folder: nothing generated is left here.
set -e
HERE=$(cd "$(dirname "$0")" && pwd); CORE=$(cd "$1" && pwd); OUT=$(mkdir -p "$2" && cd "$2" && pwd); P="$OUT/project"
rm -rf "$P"; mkdir -p "$P/core"
cp "$HERE/Main.swift" "$HERE/project.yml" "$P"; cp -R "$HERE/../web" "$P/web"
cp "$CORE/nuance_wasm.js" "$CORE/nuance_wasm.wasm" "$P/core"
cd "$P"; xcodegen -q
if [ "$3" = device ]; then
  xcodebuild -quiet -project NagoriTest.xcodeproj -scheme NagoriTest -configuration Release -destination generic/platform=iOS -derivedDataPath "$OUT/dd" \
    CODE_SIGN_STYLE=Automatic DEVELOPMENT_TEAM="$TEAM" build
else
  xcodebuild -quiet -project NagoriTest.xcodeproj -scheme NagoriTest -configuration Release -destination 'generic/platform=iOS Simulator' -derivedDataPath "$OUT/dd" CODE_SIGNING_ALLOWED=NO ARCHS=arm64 build
fi
