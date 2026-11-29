#!/usr/bin/env bash
# Builds the SL-OL companion APK with the Android SDK command-line tools
# only (aapt2, javac, d8, zipalign, apksigner) -- no Gradle.
#
#   ANDROID_HOME=~/Android/Sdk ./build.sh        -> build/slol-companion.apk
#
# Signs with the standard debug keystore (~/.android/debug.keystore).
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail

cd "$(dirname "$0")"
SDK="${ANDROID_HOME:-$HOME/Android/Sdk}"
PLATFORM="${PLATFORM:-android-35}"
BT="$SDK/build-tools/$(ls "$SDK/build-tools" | sort -V | tail -1)"
JAR="$SDK/platforms/$PLATFORM/android.jar"
KS="${KEYSTORE:-$HOME/.android/debug.keystore}"
OUT=build

rm -rf "$OUT"
mkdir -p "$OUT/res" "$OUT/classes" "$OUT/dex"

"$BT/aapt2" compile --dir res -o "$OUT/res.zip"
"$BT/aapt2" link -I "$JAR" --manifest AndroidManifest.xml -o "$OUT/base.apk" \
	"$OUT/res.zip" --auto-add-overlay

javac -source 17 -target 17 -nowarn -Xlint:-options -encoding UTF-8 \
	-cp "$JAR" -d "$OUT/classes" $(find src -name '*.java')
"$BT/d8" --min-api 31 --lib "$JAR" --output "$OUT/dex" $(find "$OUT/classes" -name '*.class')

cp "$OUT/base.apk" "$OUT/unsigned.apk"
python3 -c 'import sys, zipfile
with zipfile.ZipFile(sys.argv[1], "a", zipfile.ZIP_DEFLATED) as z:
    z.write(sys.argv[2], "classes.dex")' \
	"$OUT/unsigned.apk" "$OUT/dex/classes.dex"
"$BT/zipalign" -f -p 4 "$OUT/unsigned.apk" "$OUT/aligned.apk"
"$BT/apksigner" sign --ks "$KS" --ks-pass pass:android --key-pass pass:android \
	--out "$OUT/slol-companion.apk" "$OUT/aligned.apk"
"$BT/apksigner" verify "$OUT/slol-companion.apk"
ls -la "$OUT/slol-companion.apk"
