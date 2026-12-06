#!/bin/sh
# Launches the app on the Quest with a file and settings overrides, then prints the app's
# perf line and the compositor's FPS after it settles.
#   tools/quest_perf.sh /sdcard/Download/scan.ply budget=500000 resolution=0.7
Q=${QUEST:-192.168.1.87:5555}
FILE=$1; shift
EXTRAS=""
for kv in "$@"; do EXTRAS="$EXTRAS -e ${kv%%=*} ${kv#*=}"; done
adb -s $Q shell am force-stop io.github.benjamincbenet.splatquest
adb -s $Q logcat -c
adb -s $Q shell am start -n io.github.benjamincbenet.splatquest/android.app.NativeActivity -e file "$FILE" $EXTRAS >/dev/null
sleep ${WAIT:-25}
adb -s $Q logcat -d -s SplatQuest:* | grep -E "perf:|ERROR|Loaded" | tail -2
adb -s $Q logcat -d -s VrApi:* | grep -o "FPS=[0-9]*/[0-9]*\|App=[0-9.]*ms\|GPU%=[0-9.]*" | tail -3 | tr '\n' ' '; echo
