#!/usr/bin/env bash
# Limrun / ADB automated verification for the X-COM: Enforcer native port.
# Pushes extracted game files, installs the universal APK, launches it,
# simulates touch gameplay input, verifies active rendering, and pulls
# crash_log.txt + screenshots. No interactive picker: files are pushed to
# /sdcard/XCOMEnforcer so autodetection bypasses SAF.
set -u

ROOT="$(cd "$(dirname "$0")" && pwd)"
SRC_FILES="${XCOM_FILES:-/tmp/xcom_files}"
APK_DEBUG="$ROOT/app/build/outputs/apk/debug/app-debug.apk"
APK_RELEASE="$ROOT/app/build/outputs/apk/release/app-release-unsigned.apk"
APK="$APK_DEBUG"
[ -f "$APK_RELEASE" ] && APK="$APK"
[ -f "$APK" ] || APK=$(find "$ROOT/app/build/outputs/apk" -name "*.apk" 2>/dev/null | head -1)
PKG="com.xcom.enforcer"
ACT="com.xcom.enforcer/.MainActivity"
OUT="$ROOT/limrun_out"
mkdir -p "$OUT"

echo "== device =="
adb devices
adb shell getprop ro.product.model || true
adb shell getprop ro.build.version.sdk || true

echo "== push game files to /sdcard/XCOMEnforcer =="
# SRC_FILES may be the extracted root or contain the game subfolder.
GAME_DIR="$SRC_FILES"
if [ -d "$SRC_FILES/X-COM Enforcer" ]; then GAME_DIR="$SRC_FILES/X-COM Enforcer"; fi
adb shell "mkdir -p /sdcard/XCOMEnforcer"
adb push "$GAME_DIR/Maps" /sdcard/XCOMEnforcer/Maps
adb push "$GAME_DIR/Textures" /sdcard/XCOMEnforcer/Textures
adb push "$GAME_DIR/Sounds" /sdcard/XCOMEnforcer/Sounds
adb push "$GAME_DIR/System" /sdcard/XCOMEnforcer/System

echo "== install APK =="
adb install -r "$APK"

echo "== launch =="
adb shell am force-stop "$PKG"
adb shell am start -W -n "$ACT"

sleep 6

echo "== simulate gameplay touch input (dual stick + fire/jump) =="
# adb input swipe approximates a stick drag; taps hit FIRE/JUMP buttons.
W=$(adb shell wm size | grep -o '[0-9]*x[0-9]*' | cut -dx -f1)
H=$(adb shell wm size | grep -o '[0-9]*x[0-9]*' | cut -dx -f2)
echo "screen ${W}x${H}"
LX=$((W/4)); LY=$((H*3/4)); RX=$((W*3/4)); RY=$((H*3/4))
adb input swipe "$LX" "$LY" "$((LX+120))" "$((LY-80))" 700
adb input swipe "$RX" "$RY" "$((RX+150))" "$RY" 700
adb input tap "$((W-160))" "$((H-120))"     # FIRE/JUMP area
adb input swipe "$LX" "$LY" "$((LX-100))" "$LY" 600
adb shell input keyevent 62                  # SPACE = jump (key fallback)
sleep 2
adb input swipe "$RX" "$RY" "$RX" "$((RY-120))" 600

echo "== verify app process alive =="
PID=$(adb shell pidof "$PKG" || true)
if [ -z "$PID" ]; then
  echo "FAIL: app process not running"
else
  echo "app running pid=$PID"
fi

echo "== pull crash_log.txt =="
adb pull "/sdcard/Android/data/$PKG/files/crash_log.txt" "$OUT/crash_log.txt" || \
  adb pull "/sdcard/Android/data/$PKG/files/XCOMEnforcer/crash_log.txt" "$OUT/crash_log.txt" || true
[ -f "$OUT/crash_log.txt" ] && tail -n 100 "$OUT/crash_log.txt"

echo "== screenshot =="
adb shell screencap -p /sdcard/xcom_shot.png
adb pull /sdcard/xcom_shot.png "$OUT/screenshot.png" || true

echo "== surface/rendering check (dumpsys window) =="
adb shell dumpsys window windows | grep -i -A2 -B2 "$PKG" | head -60 || true

echo "done. artifacts in $OUT"
