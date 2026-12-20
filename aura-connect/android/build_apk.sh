#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(dirname "$SCRIPT_DIR")"
SDK_DIR="${ANDROID_HOME:-/opt/android-sdk}"
JDK_DIR="$SDK_DIR/jdk"
BUILD_TOOLS="$SDK_DIR/build-tools/34.0.0"
PLATFORM_JAR="$SDK_DIR/platforms/android-34/android.jar"
WORK_DIR="/tmp/aura-connect-apk-build"
OUT_APK="$ROOT_DIR/AuraConnect.apk"

export JAVA_HOME="$JDK_DIR"
export PATH="$JDK_DIR/bin:$BUILD_TOOLS:$PATH"

echo "[1/5] Preparing build workspace..."
rm -rf "$WORK_DIR"
mkdir -p "$WORK_DIR/compiled_res" "$WORK_DIR/gen" "$WORK_DIR/classes" "$WORK_DIR/dex"

echo "[2/5] Compiling Android resources with aapt2..."
"$BUILD_TOOLS/aapt2" compile --dir "$SCRIPT_DIR/res" -o "$WORK_DIR/compiled_res/resources.zip"

"$BUILD_TOOLS/aapt2" link \
    -o "$WORK_DIR/unsigned.unaligned.apk" \
    -I "$PLATFORM_JAR" \
    --manifest "$SCRIPT_DIR/AndroidManifest.xml" \
    --java "$WORK_DIR/gen" \
    "$WORK_DIR/compiled_res/resources.zip"

echo "[3/5] Compiling Java sources with javac..."
find "$SCRIPT_DIR/src" "$WORK_DIR/gen" -name "*.java" > "$WORK_DIR/sources.txt"
"$JDK_DIR/bin/javac" \
    --release 11 \
    -classpath "$PLATFORM_JAR" \
    -d "$WORK_DIR/classes" \
    @"$WORK_DIR/sources.txt"

echo "[4/5] Converting bytecode to DEX with d8..."
find "$WORK_DIR/classes" -name "*.class" > "$WORK_DIR/classes.txt"
"$BUILD_TOOLS/d8" \
    --lib "$PLATFORM_JAR" \
    --min-api 26 \
    --output "$WORK_DIR/dex" \
    $(cat "$WORK_DIR/classes.txt")

(cd "$WORK_DIR/dex" && "$JDK_DIR/bin/jar" uf "$WORK_DIR/unsigned.unaligned.apk" classes.dex)

echo "[5/5] Aligning and signing AuraConnect.apk..."
"$BUILD_TOOLS/zipalign" -p -f 4 "$WORK_DIR/unsigned.unaligned.apk" "$WORK_DIR/unsigned.aligned.apk"

KEYSTORE="$SCRIPT_DIR/debug.keystore"
if [ ! -f "$KEYSTORE" ]; then
    "$JDK_DIR/bin/keytool" -genkeypair \
        -keystore "$KEYSTORE" \
        -storepass android \
        -keypass android \
        -alias androiddebugkey \
        -keyalg RSA \
        -keysize 2048 \
        -validity 10000 \
        -dname "CN=AuraDE,O=AuraConnect,C=US" >/dev/null 2>&1
fi

"$BUILD_TOOLS/apksigner" sign \
    --ks "$KEYSTORE" \
    --ks-key-alias androiddebugkey \
    --ks-pass pass:android \
    --key-pass pass:android \
    --v1-signing-enabled true \
    --v2-signing-enabled true \
    --out "$OUT_APK" \
    "$WORK_DIR/unsigned.aligned.apk"

"$BUILD_TOOLS/apksigner" verify "$OUT_APK"
cp -f "$OUT_APK" "$HOME/Downloads/AuraConnect.apk" 2>/dev/null || true
echo "✅ Successfully built and signed: $OUT_APK ($(du -h "$OUT_APK" | cut -f1))"
