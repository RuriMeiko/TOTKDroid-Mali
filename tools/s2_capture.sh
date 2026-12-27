#!/bin/bash
# Captures S2NFG's and S2NSR's training data from the game on a phone: tools/s2_capture.sh <out folder> <seed>...
# One scripted run a seed (~75 s): the save is copied to a new folder, Link walks, 3 bursts of 40 frames (S2NFG) and 10 pairs (S2NSR)
# are written to the app's private files, pulled to <out>/frames/<seed> and <out>/pairs/<seed> and deleted from the phone.
# Needs a debuggable test APK (run-as). A seed is a save folder (save_0/...) already under the app's external files, one a place;
# SETTINGS a settings file there: S2NFG on (lsfg = 1, its engine), frame_rate = 60, overlay = off, touch_controls = 0, upscaler = fsr1.
# DRIVER: a Vulkan driver's .so for the run (the phone's own without it). It stops, closing nothing, when another app comes to the
# front, and never starts over a running game. tools/s2nfg_train.py and tools/s2nsr_train.py read what it leaves.
set -u
[ $# -ge 2 ] || { sed -n 2,9p "$0"; exit 2; }
P=com.totkrecompandroid; A=.TOTKRecompAndroidActivity; B=/sdcard/Android/data/$P/files; I=/data/data/$P/files/s2cap
OUT=$1; shift; SETTINGS=${SETTINGS:-s2test.ini}
LOAD='600:A:6,750:A:6,900:A:6,1100:A:6,1300:A:6,1500:A:6'  # (title, the game's menu, the newest save)
MOVE='2150:RSTICK_RIGHT:100,2150:STICK_UP:240,2360:RSTICK_LEFT:75,2390:STICK_45:45'
DUMP="LARECOMP_S2NFG_DUMP=120,LARECOMP_S2NFG_DUMP_FROM=2200,LARECOMP_S2NFG_DUMP_EVERY=90,LARECOMP_S2NFG_DUMP_BURST=40"
DUMP="$DUMP,LARECOMP_S2NSR_DUMP=10,LARECOMP_S2NSR_DUMP_FROM=2440,LARECOMP_S2NSR_DUMP_GAP=50,LARECOMP_S2NSR_DUMP_SETTLE=16,LARECOMP_S2NSR_DUMP_DIFF=6"
front() { adb shell dumpsys activity activities | grep -m1 ResumedActivity | grep -q "$1"; }
pid() { adb shell pidof $P | tr -d '\r'; }
pull() {  # <seed> <the phone's folder> <frames|pairs>
    mkdir -p "$OUT/$3/$1"
    adb exec-out "run-as $P tar cf - -C $2 ." | tar xf - -C "$OUT/$3/$1"
    n=$(adb shell "run-as $P ls $2" | grep -c bin)
    [ "$(ls "$OUT/$3/$1" | grep -c bin)" = "$n" ] && adb shell "run-as $P rm -rf $2"
    echo "$1: $n $3"
}
for seed in "$@"; do
    [ -z "$(pid)" ] || { echo "$P is running: stop"; exit 1; }
    t=$(date +%m%d%H%M%S); log=$OUT/$seed.log; mkdir -p "$OUT"
    env="LARECOMP_SETTINGS=$B/$SETTINGS,LARECOMP_SAVE_DIR=$B/capture-$t,LARECOMP_SAVE_SEED=$B/$seed,LARECOMP_INPUT=$LOAD,$MOVE"
    env="$env,$DUMP,LARECOMP_S2NFG_DUMP_DIR=$I/$t-f,LARECOMP_S2NSR_DUMP_DIR=$I/$t-s${DRIVER:+,LARECOMP_VK_DRIVER=$DRIVER}"
    adb logcat -c; adb shell am start -n $P/$A --es env "'$env'" > /dev/null
    adb logcat -v time -s TOTKRecompAndroid:V > "$log" 2>&1 & lc=$!
    sleep 6; me=$(pid); end=$(($(date +%s) + ${LIMIT:-115})); ok=0
    while [ "$(date +%s)" -lt $end ]; do
        sleep 2
        [ -n "$me" ] && [ "$(pid)" = "$me" ] || { echo "$seed: the game closed ($log)"; break; }
        front $P || { echo "another app is in front: stop, the game left as it is"; kill $lc; exit 1; }
        grep -q 'that was the last' "$log" && { ok=1; sleep 1; break; }
    done
    grep -q "capture-$t" "$log" || { echo "$seed: the run's settings were not applied: stop"; kill $lc; exit 1; }
    [ "$(pid)" = "$me" ] && adb shell am force-stop $P
    kill $lc 2> /dev/null; wait $lc 2> /dev/null
    pull "$seed" $I/$t-f frames; pull "$seed" $I/$t-s pairs
    [ $ok = 1 ] || { echo "$seed: unfinished: stop"; exit 1; }
done
