#!/bin/sh
# Build the Magisk module zip and the source zip into ../ (i.e. /workspace/work)
set -e
cd "$(dirname "$0")"
OUT=${OUT:-$(cd .. && pwd)}
[ -x build/uperf-open ] || ./build.sh
STAGE=$(mktemp -d)
cp -r magisk/. "$STAGE/"
mkdir -p "$STAGE/bin" "$STAGE/config"
cp build/uperf-open "$STAGE/bin/uperf-open"
cp config/uperf-open.json "$STAGE/config/uperf-open.json"
cp LICENSE NOTICE README.md "$STAGE/"
chmod 755 "$STAGE/bin/uperf-open" "$STAGE"/*.sh "$STAGE"/script/*.sh "$STAGE/META-INF/com/google/android/update-binary"
rm -f "$OUT/uperf-open-sd870-magisk.zip"
(cd "$STAGE" && zip -qr9 -X "$OUT/uperf-open-sd870-magisk.zip" .)
rm -rf "$STAGE"
rm -f "$OUT/uperf-open-src.zip"
(cd .. && zip -qr9 -X "$OUT/uperf-open-src.zip" uperf-open \
    -x 'uperf-open/build/*' 'uperf-open/test/fake/*' 'uperf-open/.tc/*' 'uperf-open/magisk/bin/*' '*.pyc')
ls -la "$OUT/uperf-open-sd870-magisk.zip" "$OUT/uperf-open-src.zip"
