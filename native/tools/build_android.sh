#!/bin/sh
# Builds build/SplatQuest.apk for Quest 3 (arm64 NativeActivity, no Java/Gradle).
#   tools/build_android.sh && adb install -r build/SplatQuest.apk
set -e
cd "$(dirname "$0")/.."
SDK=${ANDROID_HOME:-$HOME/Android/Sdk}
NDK=${ANDROID_NDK:-$(ls -d "$SDK"/ndk/* | sort -V | tail -1)}
BT=$(ls -d "$SDK"/build-tools/* | sort -V | tail -1)
PLATFORM=$(ls -d "$SDK"/platforms/android-3[0-9]* | sort -V | head -1)
CMAKE=$(ls -d "$SDK"/cmake/*/bin | sort -V | tail -1)
OUT=build/android
mkdir -p "$OUT"

"$CMAKE/cmake" -S . -B "$OUT/cmake" -G Ninja -DCMAKE_MAKE_PROGRAM="$CMAKE/ninja" \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=29 -DCMAKE_BUILD_TYPE=Release >/dev/null
"$CMAKE/ninja" -C "$OUT/cmake" splatquest

rm -rf "$OUT/apk" && mkdir -p "$OUT/apk/lib/arm64-v8a"
cp "$OUT/cmake/libsplatquest.so" "$OUT/apk/lib/arm64-v8a/"
"$NDK"/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip "$OUT/apk/lib/arm64-v8a/libsplatquest.so"
cp third_party/openxr-android/jni/arm64-v8a/libopenxr_loader.so "$OUT/apk/lib/arm64-v8a/"
"$BT/aapt2" link -o "$OUT/unsigned.apk" --manifest android/AndroidManifest.xml -I "$PLATFORM/android.jar"
(cd "$OUT/apk" && zip -qr ../unsigned.apk lib)
"$BT/zipalign" -f -p 4 "$OUT/unsigned.apk" "$OUT/aligned.apk"

KS=${KEYSTORE:-$HOME/.android/debug.keystore}
if [ ! -f "$KS" ]; then
  mkdir -p "$(dirname "$KS")"
  keytool -genkeypair -keystore "$KS" -storepass android -keypass android -alias androiddebugkey \
    -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Android Debug,O=Android,C=US" >/dev/null
fi
"$BT/apksigner" sign --ks "$KS" --ks-pass pass:android --key-pass pass:android --out build/SplatQuest.apk "$OUT/aligned.apk"
ls -la build/SplatQuest.apk
