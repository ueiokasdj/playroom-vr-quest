#!/usr/bin/env bash
# Linux version of AstroQuest's quest-host/build.sh (no Gradle): packages the core built by
# build-core.sh with the OpenXR host app, under our own app id and version code.
# Usage: build/build-apk.sh <source-dir (this repository)> <core-dir> <version-code> <version-name> <out.apk>
# Needs: ANDROID_SDK (build-tools 36.1.0, platform 36), ANDROID_NDK, java/javac 17, python3,
# and in <source-dir>/: bachata.apk and openxr/ (downloaded by the workflow).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
. "$here/versions.env"
src="$(cd "$1" && pwd)"; core="$(cd "$2" && pwd)"; code="$3"; vname="$4"; apk_out="$5"
host="$src/quest-host"
out="$src/.work/quest"
SDK=${ANDROID_SDK:?}; NDK=${ANDROID_NDK:?}
BT="$SDK/build-tools/36.1.0"; PLATFORM_JAR="$SDK/platforms/android-36/android.jar"
CLANG="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/clang++"
BACHATA_APK="$src/bachata.apk"; OPENXR="$src/openxr"
driver="turnip-vauzi-7xx-EMULATOR.zip"
prefix_map="-ffile-prefix-map=$src/="
for f in "$CLANG" "$BT/aapt2" "$PLATFORM_JAR" "$BACHATA_APK" "$core/shadps4-arm64-fex" \
         "$core/libkgsl_compat.so" "$OPENXR/jni/arm64-v8a/libopenxr_loader.so"; do
  [[ -e "$f" ]] || { echo "missing: $f" >&2; exit 1; }
done

rm -rf "$out"; mkdir -p "$out/apk/lib/arm64-v8a" "$out/apk/assets" "$out/classes" "$out/dex" "$out/runtime" "$out/bachata"
echo "== runtime"
unzip -q -o "$BACHATA_APK" "assets/runtime/runtime.zip" "assets/drivers/$driver" \
  "lib/arm64-v8a/libbachata_host_loader.so" -d "$out/bachata"
unzip -q -o "$out/bachata/assets/runtime/runtime.zip" "host/*" -d "$out/runtime"
rm -rf "$out/runtime/host/shadps4-arm64-fex" "$out/runtime/host/fexcore-guest-harness" \
       "$out/runtime/host/fexcore-smoke" "$out/runtime/host/lib" "$out/runtime/host/vulkan"
cp "$out/bachata/lib/arm64-v8a/libbachata_host_loader.so" "$out/apk/lib/arm64-v8a/libastro_ld.so"
mkdir -p "$out/runtime/drivers/turnip"
unzip -q -o "$out/bachata/assets/drivers/$driver" -d "$out/runtime/drivers/turnip"
[[ -f "$out/runtime/drivers/turnip/freedreno_icd.aarch64.json" ]] || { echo "no Turnip ICD" >&2; exit 1; }
cp "$core/shadps4-arm64-fex" "$out/runtime/host/shadps4-arm64-fex"
cp "$core/libkgsl_compat.so" "$out/runtime/host/libkgsl_compat.so"
python3 - "$out/runtime" "$out/apk/assets/runtime.zip" "$out/apk/assets/runtime.stamp" <<'PY'
import hashlib, os, sys, zipfile
source, target, stamp = sys.argv[1:4]
digest = hashlib.sha256()
with zipfile.ZipFile(target, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as archive:
    for folder, _, files in sorted(os.walk(source)):
        for name in sorted(files):
            path = os.path.join(folder, name)
            rel = os.path.relpath(path, source).replace(os.sep, "/")
            data = open(path, "rb").read()
            digest.update(rel.encode() + b"\0" + data)
            info = zipfile.ZipInfo(rel, (2026, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o755 << 16
            archive.writestr(info, data)
open(stamp, "w").write(digest.hexdigest() + "\n")
print("runtime.zip", os.path.getsize(target) // (1 << 20), "MB")
PY

echo "== native"
"$CLANG" --target=aarch64-linux-android32 -std=c++20 -O2 -fPIC -fvisibility=hidden "$prefix_map" \
  -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
  -I "$OPENXR/prefab/modules/headers/include" \
  -I "$src/shadps4-arm64-main/src/core/vr" -I "$src/shadps4-arm64-main/src/input" \
  "$host"/cpp/main.cpp "$host"/cpp/core_process.cpp "$host"/cpp/xr_host.cpp "$host"/cpp/gl_frames.cpp \
  "$host"/cpp/self_test.cpp "$host"/cpp/log.cpp "$host"/cpp/xr_probe.cpp \
  "$host"/cpp/tv_server.cpp "$host"/cpp/tv_encoder_android.cpp \
  -shared -static-libstdc++ -Wl,--no-undefined -Wl,-soname,libastrovr.so \
  -L "$OPENXR/jni/arm64-v8a" -lopenxr_loader \
  -lEGL -lGLESv3 -landroid -lnativewindow -laaudio -lmediandk -llog -lz \
  -o "$out/apk/lib/arm64-v8a/libastrovr.so"
cp "$OPENXR/jni/arm64-v8a/libopenxr_loader.so" "$out/apk/lib/arm64-v8a/"
mkdir -p "$out/apk/assets/tv"; cp "$host/tv/index.html" "$out/apk/assets/tv/index.html"

echo "== java"
javac -Xlint:-options -source 11 -target 11 -classpath "$PLATFORM_JAR" -d "$out/classes" \
  "$host"/java/com/astrobotquest/vrhost/*.java
java -cp "$BT/lib/d8.jar" com.android.tools.r8.D8 --lib "$PLATFORM_JAR" --min-api 32 \
  --output "$out/dex" $(find "$out/classes" -name "*.class")
cp "$out/dex/classes.dex" "$out/apk/classes.dex"

echo "== package ($APP_ID $vname code $code)"
res="$out/res"; cp -r "$host/res" "$res"
sed -i "s|<string name=\"app_name\">[^<]*<|<string name=\"app_name\">$APP_LABEL<|" "$res/values/strings.xml"
"$BT/aapt2" compile --dir "$res" -o "$out/res.zip"
"$BT/aapt2" link -o "$out/base.apk" -I "$PLATFORM_JAR" --manifest "$host/AndroidManifest.xml" \
  -A "$out/apk/assets" --debug-mode \
  --rename-manifest-package "$APP_ID" --rename-instrumentation-target-package "$APP_ID" \
  --version-code "$code" --version-name "$vname" --replace-version \
  --min-sdk-version 32 --target-sdk-version 32 "$out/res.zip"
python3 - "$out/base.apk" "$out/apk" <<'PY'
import os, sys, zipfile
apk, staging = sys.argv[1:3]
with zipfile.ZipFile(apk, "a", zipfile.ZIP_DEFLATED) as archive:
    archive.write(os.path.join(staging, "classes.dex"), "classes.dex")
    libs = os.path.join(staging, "lib", "arm64-v8a")
    for name in sorted(os.listdir(libs)):
        archive.write(os.path.join(libs, name), "lib/arm64-v8a/" + name)
PY
"$BT/zipalign" -p -f 4 "$out/base.apk" "$out/aligned.apk"
java -jar "$BT/lib/apksigner.jar" sign --ks "$here/../android-signing/debug.keystore" \
  --ks-pass pass:android --key-pass pass:android --out "$apk_out" "$out/aligned.apk"
"$BT/aapt2" dump badging "$apk_out" | head -3
ls -la "$apk_out"
