#!/bin/sh
# RCVR - builds the player release zip from the current build:
#   <out>/RCVR_<version>_EarlyAccess.zip  (and the folder it was made from)
# usage: tools/make_release.sh [out-dir]       (default: ./dist)
# It holds: GameData/System/{d3d8.dll, openvr_api.dll, rcvr.ini (fresh defaults)}, README.txt (the player guide),
# Manual.md (README.md without its building notes and code map), Play RC in VR.bat, LICENSES/ (RCVR's licence and the
# third-party ones).
# Text files get Windows line ends.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
VER=$(sed -n 's/^#define RCVR_VERSION "\(.*\)"/\1/p' "$ROOT/src/common.h")
OUT=${1:-$ROOT/dist}
NAME=RCVR_${VER}_EarlyAccess
STAGE=$OUT/$NAME
[ -f "$ROOT/build/d3d8.dll" ] || { echo "no build/d3d8.dll - build first"; exit 1; }
crlf() { sed -e 's/\r$//' -e 's/$/\r/' "$1" > "$2"; }
rm -rf "$STAGE" "$OUT/$NAME.zip"
mkdir -p "$STAGE/GameData/System" "$STAGE/LICENSES"
cp "$ROOT/build/d3d8.dll" "$ROOT/third_party/openvr/bin/win32/openvr_api.dll" "$STAGE/GameData/System/"
crlf "$ROOT/rcvr.ini" "$STAGE/GameData/System/rcvr.ini"
sed "s/@VERSION@/$VER/g" "$ROOT/release/README.txt" > "$STAGE/README.tmp" && crlf "$STAGE/README.tmp" "$STAGE/README.txt" && rm "$STAGE/README.tmp"
crlf "$ROOT/release/Play RC in VR.bat" "$STAGE/Play RC in VR.bat"
# the manual: everything up to the building notes (they and the code map that follows are for developers)
awk '/^## Building/{exit} {print}' "$ROOT/README.md" > "$STAGE/Manual.tmp" && crlf "$STAGE/Manual.tmp" "$STAGE/Manual.md" && rm "$STAGE/Manual.tmp"
crlf "$ROOT/LICENSE" "$STAGE/LICENSES/RCVR-LICENSE.txt"
crlf "$ROOT/release/THIRD-PARTY-NOTICES.txt" "$STAGE/LICENSES/THIRD-PARTY-NOTICES.txt"
crlf "$ROOT/third_party/d3d8to9/LICENSE.md" "$STAGE/LICENSES/d3d8to9-LICENSE.txt"
crlf "$ROOT/third_party/minhook/LICENSE.txt" "$STAGE/LICENSES/MinHook-LICENSE.txt"
crlf "$ROOT/third_party/openvr/LICENSE" "$STAGE/LICENSES/OpenVR-LICENSE.txt"
crlf "$ROOT/third_party/notices/UEViewer-LICENSE.txt" "$STAGE/LICENSES/UEViewer-LICENSE.txt"
crlf "$ROOT/third_party/notices/Pillow-LICENSE.txt" "$STAGE/LICENSES/Pillow-LICENSE.txt"
(cd "$STAGE" && zip -qrX "../$NAME.zip" GameData README.txt Manual.md "Play RC in VR.bat" LICENSES)
echo "$OUT/$NAME.zip"
