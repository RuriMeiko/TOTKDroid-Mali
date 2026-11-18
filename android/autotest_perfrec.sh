#!/bin/bash
# perfrec.sh <label> [extra env]: run trace replay, simpleperf all threads from replay+6.5s for 4s, plus screenrecord
L=$1; EX=${2:-}; D=/sdcard/Android/data/com.totkrecompandroid.dev/files; P=com.totkrecompandroid.dev
cd ~/TOTKDroid; O=android/out/autotest/rec; adb logcat -c
ADB_MODE=local SECS=45 WARM=35 COOL_SKIN=41.0 COOL_CPU=65 SHOT_TS="40" bash android/autotest_ssh.sh $L \
  "${EX:+$EX,}LARECOMP_INPUT_REPLAY=$D/totk_trace_w2.txt,LARECOMP_INPUT_START_FRAME=920" > $O/$L.run.log 2>&1 &
AP=$!
for i in $(seq 1 600); do adb logcat -d -s TOTKRecompAndroid 2>/dev/null | grep -q "replay started" && break; sleep 0.3; done
adb shell screenrecord --time-limit 14 --bit-rate 20000000 /sdcard/Download/$L.mp4 &
SR=$!
sleep 6
adb shell "simpleperf record --app $P --duration 4.5 -f 2000 -o /data/local/tmp/$L.data" > $O/$L.perf.txt 2>&1
wait $SR
adb pull /data/local/tmp/$L.data $O/ >/dev/null; adb pull /sdcard/Download/$L.mp4 $O/ >/dev/null; adb shell rm -f /sdcard/Download/$L.mp4
wait $AP; echo "run rc=$?"; tail -2 $O/$L.perf.txt; ls -la $O/$L.data
