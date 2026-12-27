#!/bin/bash
# tools/mali_ref_runs.sh <runs file> <out dir>: TOTK reference runs on an Android phone (docs/RESULTADOS-MALI.md, M04).
# Each line of the runs file: name apk-file driver(sx2|sys) seconds [extra LARECOMP env, ';' between], e.g.
#   b1 base.apk sx2 200
#   t1 diag.apk sx2 200 LARECOMP_TEXTURE_TRACE=1;LARECOMP_VK_PROF=1
# A copy of the save seed per run (LARECOMP_SAVE_SEED / LARECOMP_SAVE_DIR), a test-only settings file, the save
# loaded by scripted presses; present times from SurfaceFlinger (--latency of the game's BLAST layer, every 8 s).
# Installs an APK (adb install -r -d) only when the next run's differs; reinstall the user's own build afterwards.
# Refuses to start over anything; force-stops only the TOTK it started.
# Environment: ANDROID_SERIAL (required), SETTINGS (local .ini pushed as files/ref_base.ini), SEED (save seed folder
# name under files/, default seed-100pct-1102), SX2 (driver library path for "sx2"), CUR (APK already installed),
# MOVE (more LARECOMP_INPUT presses after the load, e.g. 1700:RSTICK_RIGHT:150,1900:STICK_UP:400).
# tools/mali_ref_analyze.py <out dir>/<run>... reads the results.
set -u
export MSYS_NO_PATHCONV=1
: "${ANDROID_SERIAL:?set ANDROID_SERIAL}" "${SETTINGS:?set SETTINGS to a settings .ini}"
LIST=$(cd "$(dirname "$1")" && pwd)/$(basename "$1"); OUTD=$(mkdir -p "$2" && cd "$2" && pwd)
APKD=$(cd "$(dirname "$1")" && { pwd -W 2>/dev/null || pwd; })  # (Git Bash: a Windows path, since adb.exe gets it unconverted)
P=com.totkrecompandroid; B=/sdcard/Android/data/$P/files
SX2=${SX2:-/data/user/0/$P/files/drivers/malisx2-0.7.0-7ff78affed/libvulkan_malisx2.so}
SEED=${SEED:-seed-100pct-1102}
LOAD='600:A:6,750:A:6,900:A:6,1100:A:6,1300:A:6,1500:A:6'
[ -n "${MOVE:-}" ] && LOAD="$LOAD,$MOVE"
adb push "$SETTINGS" $B/ref_base.ini >/dev/null || { echo "push failed"; exit 1; }
CUR=${CUR:-none}
mapfile -t RUNS < "$LIST"  # (read up front: adb shell would eat a loop's stdin)
for line in "${RUNS[@]}"; do
  read -r r apk drv END extra <<< "$line"
  [ -z "${r:-}" ] && continue
  case "$r" in \#*) continue;; esac
  OUT=$OUTD/$r; rm -rf "$OUT"; mkdir -p "$OUT"
  [ -n "$(adb shell pidof $P | tr -d '\r')" ] && { echo "TOTK already running: stop"; exit 1; }
  adb shell dumpsys activity activities | grep -m1 ResumedActivity | grep -q -i launcher || { echo "someone is on the phone: stop"; exit 1; }
  if [ "$apk" != "$CUR" ]; then
    adb install -r -d "$APKD/$apk" 2>&1 | tail -1 | grep -q Success || { echo "install of $apk failed"; exit 6; }
    CUR=$apk; echo "installed $apk"
  fi
  case $drv in sx2) DRV=$SX2;; *) DRV=;; esac
  T=$(date +%m%d%H%M%S)
  ENV="LARECOMP_VK_DRIVER=$DRV,LARECOMP_SETTINGS=$B/ref_base.ini,LARECOMP_SAVE_DIR=$B/gentest-ref-$T,LARECOMP_SAVE_SEED=$B/$SEED,LARECOMP_INPUT=$LOAD"
  [ -n "${extra:-}" ] && ENV="$ENV,${extra//;/,}"
  echo "=== $r $(date +%H:%M:%S) apk=$apk drv=$drv END=$END extra=${extra:-}"
  echo "$ENV" > "$OUT/env.txt"
  adb logcat -c
  adb shell am start -n $P/$P.TOTKRecompAndroidActivity --es env "$ENV" | tail -1
  (timeout $((END + 10)) adb logcat -v time -s TOTKRecompAndroid:V DEBUG:V libc:F > "$OUT/log.txt" 2>&1 &)
  sleep 3
  PID=$(adb shell pidof $P | tr -d '\r'); [ -n "$PID" ] || { echo "did not start"; exit 2; }
  start=$(date +%s); checked=0; L=""; n=0; lastsf=0
  while [ $(( $(date +%s) - start )) -lt "$END" ]; do
    sleep 2; el=$(( $(date +%s) - start ))
    if [ $checked = 0 ] && [ $el -ge 15 ]; then checked=1
      grep -q "gentest-ref-$T" "$OUT/log.txt" || { echo "ENV NOT APPLIED: stopping"; adb shell am force-stop $P; exit 3; }; fi
    [ "$(adb shell pidof $P | tr -d '\r')" = "$PID" ] || { echo "TOTK exited at $el s"; break; }
    [ $el -lt 12 ] || adb shell dumpsys activity activities | grep -m1 ResumedActivity | grep -q $P || { echo "not in front at $el s: series stopped, app left as it is"; exit 4; }
    if [ $el -ge 10 ] && [ $((el - lastsf)) -ge 8 ]; then lastsf=$el
      [ -n "$L" ] || { L=$(adb shell dumpsys SurfaceFlinger --list | grep "^SurfaceView\[$P" | grep -m1 "(BLAST)" | tr -d '\r'); echo "$L" > "$OUT/sf_layer.txt"; }
      [ -n "$L" ] && { adb shell "dumpsys SurfaceFlinger --latency '$L'" > "$OUT/sf_$(printf %03d $n).txt"; echo "t $el" >> "$OUT/sf_$(printf %03d $n).txt"; n=$((n+1)); }
    fi
  done
  timeout 40 adb exec-out screencap -p > "$OUT/end.png"
  [ "$(adb shell pidof $P | tr -d '\r')" = "$PID" ] && adb shell am force-stop $P
  sleep 2
  [ -n "$(adb shell pidof $P | tr -d '\r')" ] && { echo "TOTK STILL RUNNING"; exit 5; }
  grep -a "\[vk\] t=" "$OUT/log.txt" | tail -1 | cut -c40-160
  sleep 8
done
echo "ALL DONE $(date +%H:%M:%S) CUR=$CUR"
