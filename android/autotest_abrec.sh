#!/bin/bash
# usage: abrec.sh <label> <fix 0|1>
L=$1; FIX=$2; D=/sdcard/Android/data/com.totkrecompandroid.dev/files
cd ~/TOTKDroid
adb logcat -c
ADB_MODE=local SECS=60 WARM=35 COOL_SKIN=41.0 COOL_CPU=65 SHOT_TS="45" bash android/autotest_ssh.sh $L \
  "LARECOMP_MENU_CLOSE_FIX=$FIX,${EXTRA:+$EXTRA,}LARECOMP_INPUT_REPLAY=$D/totk_trace_w2.txt,LARECOMP_INPUT_START_FRAME=920" > android/out/autotest/rec/$L.run.log 2>&1 &
AP=$!
for i in $(seq 1 600); do
  adb logcat -d -s TOTKRecompAndroid 2>/dev/null | grep -q "replay started" && break; sleep 0.5
done
date +%s.%N > android/out/autotest/rec/$L.t0
adb shell screenrecord --time-limit 40 --bit-rate 20000000 /sdcard/Download/$L.mp4
adb pull /sdcard/Download/$L.mp4 android/out/autotest/rec/ >/dev/null && adb shell rm /sdcard/Download/$L.mp4
adb logcat -d -s TOTKRecompAndroid | grep -E "replay started" | tail -1
wait $AP; echo "run rc=$?"; grep -E "^fps_(mean|median|min)|skin_peak" android/out/autotest/rec/$L.run.log
