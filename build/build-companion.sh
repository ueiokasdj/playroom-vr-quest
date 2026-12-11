#!/usr/bin/env bash
# Builds PlayRoom VR TV, the companion app for phones, tablets and Android TV (no Gradle).
# Usage: build/build-companion.sh <version-code> <version-name> <out.apk>
# Needs: ANDROID_SDK (build-tools 36.1.0, platform 36), java/javac 17, python3.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
code="$1"; vname="$2"; apk_out="$3"
src="$here/../companion"
SDK=${ANDROID_SDK:?}
BT="$SDK/build-tools/36.1.0"; PLATFORM_JAR="$SDK/platforms/android-36/android.jar"
out="$(mktemp -d)"
mkdir -p "$out/res" "$out/classes" "$out/dex"
cp -r "$src/res/." "$out/res/"
"$BT/aapt2" compile --dir "$out/res" -o "$out/res.zip"
"$BT/aapt2" link -o "$out/base.apk" -I "$PLATFORM_JAR" --manifest "$src/AndroidManifest.xml" \
  --version-code "$code" --version-name "$vname" --replace-version \
  --min-sdk-version 24 --target-sdk-version 34 "$out/res.zip"
javac -Xlint:-options -source 11 -target 11 -classpath "$PLATFORM_JAR" -d "$out/classes" \
  $(find "$src/java" -name "*.java")
java -cp "$BT/lib/d8.jar" com.android.tools.r8.D8 --lib "$PLATFORM_JAR" --min-api 24 \
  --output "$out/dex" $(find "$out/classes" -name "*.class")
(cd "$out/dex" && zip -q "$out/base.apk" classes.dex)
"$BT/zipalign" -p -f 4 "$out/base.apk" "$out/aligned.apk"
java -jar "$BT/lib/apksigner.jar" sign --ks "$here/../android-signing/debug.keystore" \
  --ks-pass pass:android --key-pass pass:android --out "$apk_out" "$out/aligned.apk"
"$BT/aapt2" dump badging "$apk_out" | head -3
ls -la "$apk_out"
